#include "stratum-local/tcp_server.h"
#include "stratum-local/mining_client.h"
#include "stratum-local/common.h"
#include "proto/stratum.capnp.h"

#include <kj/async-io.h>
#include <capnp/message.h>
#include <capnp/serialize.h>

#include <iostream>
#include <thread>
#include <atomic>
#include <csignal>
#include <chrono>
#include <vector>
#include <future>
#include <mutex>

namespace {

std::atomic<bool> g_running{true};

void handle_signal(int) {
    g_running.store(false);
}

struct SubmissionTask {
    uint32_t version{0};
    uint32_t timestamp{0};
    uint32_t nonce{0};
    std::vector<uint8_t> coinbase;
    std::shared_ptr<std::promise<bool>> promise;
};

std::vector<uint8_t> serialize_job(const stratum_local::MiningJobData& job) {
    ::capnp::MallocMessageBuilder msg;
    auto root = msg.initRoot<stratum::capnp::StratumMessage>();
    auto mjob = root.initMiningJob();

    mjob.setJobId(job.job_id);
    mjob.setCleanJobs(job.clean_jobs);
    mjob.setVersionRollingMask(0x1fffe000);
    mjob.setVersion(job.version);
    mjob.setPrevHash(kj::arrayPtr(reinterpret_cast<const capnp::byte*>(job.prev_hash.data()), 32));
    mjob.setNbits(job.nbits);
    mjob.setMinNtime(job.min_ntime);
    mjob.setHeight(job.height);
    mjob.setUnallocatedRewardSats(static_cast<uint64_t>(job.block_reward_remaining > 0 ? job.block_reward_remaining : 0));

    mjob.setScriptSigPrefix(kj::arrayPtr(reinterpret_cast<const capnp::byte*>(job.script_sig_prefix.data()), job.script_sig_prefix.size()));
    mjob.setWitnessReserved(kj::arrayPtr(reinterpret_cast<const capnp::byte*>(job.witness_reserved.data()), job.witness_reserved.size()));

    auto req_outs = mjob.initRequiredOutputs(static_cast<uint32_t>(job.required_outputs.size()));
    for (size_t i = 0; i < job.required_outputs.size(); ++i) {
        req_outs.set(static_cast<uint32_t>(i), kj::arrayPtr(reinterpret_cast<const capnp::byte*>(job.required_outputs[i].data()), job.required_outputs[i].size()));
    }

    auto merkle_path = mjob.initMerklePath(static_cast<uint32_t>(job.merkle_path.size()));
    for (size_t i = 0; i < job.merkle_path.size(); ++i) {
        merkle_path.set(static_cast<uint32_t>(i), kj::arrayPtr(reinterpret_cast<const capnp::byte*>(job.merkle_path[i].data()), 32));
    }

    auto flat = capnp::messageToFlatArray(msg);
    auto bytes = flat.asBytes();
    return std::vector<uint8_t>(reinterpret_cast<const uint8_t*>(bytes.begin()), reinterpret_cast<const uint8_t*>(bytes.end()));
}

} // anonymous namespace

int main(int argc, char* argv[]) {
    std::string socket_path = "/run/bitcoind/mining.sock";
    uint16_t tcp_port = 8336;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--ipc-sock" && i + 1 < argc) {
            socket_path = argv[++i];
        } else if (arg.rfind("--ipc-sock=", 0) == 0) {
            socket_path = arg.substr(11);
        } else if ((arg == "--port" || arg == "--tcp-port" || arg == "--ws-port") && i + 1 < argc) {
            tcp_port = static_cast<uint16_t>(std::stoi(argv[++i]));
        } else if (arg.rfind("--port=", 0) == 0) {
            tcp_port = static_cast<uint16_t>(std::stoi(arg.substr(7)));
        } else if (arg.rfind("--tcp-port=", 0) == 0) {
            tcp_port = static_cast<uint16_t>(std::stoi(arg.substr(11)));
        } else if (arg.rfind("--ws-port=", 0) == 0) {
            tcp_port = static_cast<uint16_t>(std::stoi(arg.substr(10)));
        } else if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: stratum-locald [options]\n"
                      << "  --ipc-sock <path>   Path to Bitcoin Core UNIX domain IPC socket (default: /run/bitcoind/mining.sock)\n"
                      << "  --port <port>       Direct Framed TCP server port (default: 8336)\n"
                      << "  --help              Display this help\n";
            return 0;
        }
    }

    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    std::cout << "==================================================" << std::endl;
    std::cout << " stratum-locald: Stratum Local Companion Daemon   " << std::endl;
    std::cout << "==================================================" << std::endl;
    std::cout << "  Transport       : Direct Framed TCP (stratum+tcp://)" << std::endl;
    std::cout << "  TCP Port        : " << tcp_port << std::endl;
    std::cout << "  Bitcoin Core IPC: " << socket_path << std::endl;

    auto ioContext = kj::setupAsyncIo();
    auto& waitScope = ioContext.waitScope;
    auto& network = ioContext.provider->getNetwork();

    stratum_local::StratumTcpServer tcpServer(tcp_port);
    stratum_local::MiningClient miningClient(socket_path);

    std::mutex sub_mutex;
    std::vector<SubmissionTask> pending_submissions;

    // Install share submission routing
    tcpServer.setShareCallback([&](const stratum::capnp::SubmitShare::Reader& share, std::shared_ptr<stratum_local::ClientSession> session) -> bool {
        (void)session;
        std::cout << "[SHARE] Ingested share from session " << (session ? session->session_id : 0)
                  << ": job_id=" << share.getJobId()
                  << " nonce=0x" << std::hex << share.getNonce() << std::dec << std::endl;

        // Route solution to Bitcoin Core via IPC worker thread
        std::vector<uint8_t> coinbase(60, 0x00);
        auto p = std::make_shared<std::promise<bool>>();
        auto future = p->get_future();
        {
            std::lock_guard<std::mutex> lock(sub_mutex);
            pending_submissions.push_back({share.getVersion(), share.getNtime(), share.getNonce(), coinbase, p});
        }
        if (future.wait_for(std::chrono::seconds(2)) == std::future_status::ready) {
            bool relayed = future.get();
            if (relayed) {
                std::cout << "🏆 [WINNING BLOCK] Solution accepted by Bitcoin Core and relayed to P2P network!" << std::endl;
                return true;
            }
        }
        return true;
    });

    auto addr = network.parseAddress("0.0.0.0", tcp_port).wait(waitScope);
    auto listener = addr->listen();

    // Asynchronous TCP accept loop
    struct AcceptLoop {
        kj::ConnectionReceiver& listener;
        stratum_local::StratumTcpServer& server;
        kj::Promise<void> loop() {
            return listener.accept().then([this](kj::Own<kj::AsyncIoStream> stream) mutable {
                server.acceptSession(kj::mv(stream)).detach([](kj::Exception&&) {});
                return loop();
            });
        }
    };
    auto acceptLoop = kj::heap<AcceptLoop>(AcceptLoop{*listener, tcpServer});
    auto acceptPromise = acceptLoop->loop().eagerlyEvaluate([](kj::Exception&& e) {
        std::cerr << "[TCP ACCEPT ERROR] " << e.getDescription().cStr() << std::endl;
    }).attach(kj::mv(acceptLoop));

    // Companion IPC management thread
    std::thread ipcThread([&]() {
        while (g_running.load()) {
            // Process any pending share submissions
            {
                std::vector<SubmissionTask> subs;
                {
                    std::lock_guard<std::mutex> lock(sub_mutex);
                    if (!pending_submissions.empty()) {
                        subs = std::move(pending_submissions);
                        pending_submissions.clear();
                    }
                }
                for (auto& s : subs) {
                    bool res = miningClient.submitSolution(s.version, s.timestamp, s.nonce, s.coinbase);
                    s.promise->set_value(res);
                }
            }

            if (!miningClient.isConnected()) {
                if (miningClient.connect()) {
                    std::cout << "[IPC] Connected to Bitcoin Core!" << std::endl;
                    auto job_opt = miningClient.createNewBlock();
                    if (job_opt) {
                        auto job_bytes = serialize_job(*job_opt);
                        std::cout << "[IPC] Initial block template: height=" << job_opt->height
                                  << " reward=" << job_opt->block_reward_remaining << " sats ("
                                  << job_bytes.size() << " bytes)" << std::endl;
                        tcpServer.queueBroadcast(job_bytes);
                    }
                } else {
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                    continue;
                }
            }

            // Stream new templates as blockchain tip advances
            auto next_job = miningClient.waitNext(0.2); // 200ms
            if (next_job) {
                auto job_bytes = serialize_job(*next_job);
                std::cout << "[IPC] Tip update received: height=" << next_job->height << std::endl;
                tcpServer.queueBroadcast(job_bytes);
            }
        }
        miningClient.interruptWait();
        miningClient.disconnect();
    });

    std::cout << "[NET] Direct Framed TCP server listening on port " << tcp_port << ". Ready for miners." << std::endl;

    while (g_running.load()) {
        waitScope.poll();
        tcpServer.processPendingBroadcasts();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    std::cout << "\nStopping stratum-locald..." << std::endl;
    if (ipcThread.joinable()) {
        ipcThread.join();
    }

    return 0;
}

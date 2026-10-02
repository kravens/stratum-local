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
#include <map>
#include <unordered_set>

namespace {

std::atomic<bool> g_running{true};

void handle_signal(int) {
    g_running.store(false);
}

struct ValidationTask {
    std::vector<uint8_t> block;
    std::shared_ptr<std::promise<stratum_local::CheckBlockResult>> promise;
};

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
    bool disallow_unallocated_funds = true;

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
        } else if (arg == "--allow-unallocated-funds") {
            disallow_unallocated_funds = false;
        } else if (arg == "--disallow-unallocated-funds=false" || arg == "--disallow-unallocated-funds=0" || arg == "--no-disallow-unallocated-funds") {
            disallow_unallocated_funds = false;
        } else if (arg == "--disallow-unallocated-funds" || arg == "--disallow-unallocated-funds=true" || arg == "--disallow-unallocated-funds=1") {
            disallow_unallocated_funds = true;
        } else if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: stratum-locald [options]\n"
                      << "  --ipc-sock <path>            Path to Bitcoin Core UNIX domain IPC socket (default: /run/bitcoind/mining.sock)\n"
                      << "  --port <port>                Direct Framed TCP server port (default: 8336)\n"
                      << "  --allow-unallocated-funds    Allow shares that leave unallocated block rewards (default: false)\n"
                      << "  --disallow-unallocated-funds Disallow shares that leave unallocated block rewards (default: true)\n"
                      << "  --help                       Display this help\n";
            return 0;
        }
    }

    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    std::cout << "==================================================" << std::endl;
    std::cout << " stratum-locald: Stratum Local Companion Daemon   " << std::endl;
    std::cout << "==================================================" << std::endl;
    std::cout << "  Transport                 : Direct Framed TCP (stratum+tcp://)" << std::endl;
    std::cout << "  TCP Port                  : " << tcp_port << std::endl;
    std::cout << "  Bitcoin Core IPC          : " << socket_path << std::endl;
    std::cout << "  Disallow Unallocated Funds: " << (disallow_unallocated_funds ? "ENABLED (default: shares leaving unallocated funds rejected)" : "DISABLED (unallocated funds allowed)") << std::endl;

    auto ioContext = kj::setupAsyncIo();
    auto& waitScope = ioContext.waitScope;
    auto& network = ioContext.provider->getNetwork();

    stratum_local::StratumTcpServer tcpServer(tcp_port);
    stratum_local::MiningClient miningClient(socket_path);

    std::mutex sub_mutex;
    std::vector<ValidationTask> pending_validations;
    std::vector<SubmissionTask> pending_submissions;

    std::mutex jobs_mutex;
    std::map<uint64_t, stratum_local::MiningJobData> active_jobs;

    std::mutex val_mutex;
    std::unordered_set<std::string> validated_keys;

    // Install share submission routing conforming to BIP Sections 3 & 5
    tcpServer.setShareCallback([&](const stratum::capnp::SubmitShare::Reader& share, std::shared_ptr<stratum_local::ClientSession> session) -> stratum_local::StratumTcpServer::ShareResult {
        if (!session) {
            return {stratum::capnp::ShareStatus::OTHER_ERROR, "invalid-session", false};
        }

        uint64_t job_id = share.getJobId();
        stratum_local::MiningJobData job;
        {
            std::lock_guard<std::mutex> lock(jobs_mutex);
            auto it = active_jobs.find(job_id);
            if (it == active_jobs.end()) {
                return {stratum::capnp::ShareStatus::STALE_SHARE, "stale-job", false};
            }
            job = it->second;
        }

        // 1. ScriptSig Length Ceiling Check (BIP Section 1 & Section 7.1)
        auto miner_extranonce = share.getExtranonce();
        size_t script_sig_len = job.script_sig_prefix.size() + session->extranonce_prefix.size() + miner_extranonce.size();
        if (script_sig_len > 100) {
            return {stratum::capnp::ShareStatus::INVALID_COINBASE, "scriptsig-too-long", false};
        }

        // 2. BIP 320 Version Mask Check
        uint32_t version_mask = 0x1fffe000;
        if (((share.getVersion() ^ job.version) & ~version_mask) != 0) {
            return {stratum::capnp::ShareStatus::INVALID_VERSION, "invalid-version-mask", false};
        }

        // 3. nTime Bounds Check
        uint32_t now = static_cast<uint32_t>(time(nullptr));
        if (share.getNtime() < job.min_ntime) {
            return {stratum::capnp::ShareStatus::INVALID_TIME, "time-too-old", false};
        }
        if (share.getNtime() > now + 7200) {
            return {stratum::capnp::ShareStatus::INVALID_TIME, "time-too-new", false};
        }

        // 4. Extract and Validate Payout Outputs (Defensive Node Shielding)
        std::vector<std::vector<uint8_t>> payout_outputs;
        uint64_t payout_total_sats = 0;
        for (auto out_reader : share.getPayoutOutputs()) {
            std::vector<uint8_t> out_bytes(out_reader.begin(), out_reader.end());
            if (out_bytes.size() < 9) {
                return {stratum::capnp::ShareStatus::INVALID_COINBASE, "malformed-payout-output", false};
            }
            // Extract nValue (8 bytes LE)
            uint64_t n_val = 0;
            for (size_t i = 0; i < 8; ++i) {
                n_val |= static_cast<uint64_t>(out_bytes[i]) << (8 * i);
            }
            payout_total_sats += n_val;

            // ScriptPubKey length & Script {0} prohibition
            uint64_t spk_len = 0;
            size_t cs_len = 0;
            if (!stratum_local::read_compact_size(std::span<const uint8_t>(out_bytes.data() + 8, out_bytes.size() - 8), spk_len, cs_len)) {
                return {stratum::capnp::ShareStatus::INVALID_COINBASE, "malformed-payout-script", false};
            }
            if (spk_len == 0) {
                return {stratum::capnp::ShareStatus::INVALID_COINBASE, "script0-prohibited", false};
            }
            if (8 + cs_len + spk_len != out_bytes.size()) {
                return {stratum::capnp::ShareStatus::INVALID_COINBASE, "payout-output-size-mismatch", false};
            }
            payout_outputs.push_back(std::move(out_bytes));
        }

        // Reward bounds check
        uint64_t unallocated_reward = static_cast<uint64_t>(job.block_reward_remaining > 0 ? job.block_reward_remaining : 0);
        if (payout_total_sats > unallocated_reward) {
            std::cout << "[SHARE REJECT] #" << share.getShareId()
                      << " worker=" << session->user_identity
                      << " reward overclaim: claimed=" << payout_total_sats
                      << " available=" << unallocated_reward << std::endl;
            return {stratum::capnp::ShareStatus::INVALID_COINBASE, "reward-overclaim", false};
        }
        if (disallow_unallocated_funds && payout_total_sats < unallocated_reward) {
            std::cout << "[SHARE REJECT] #" << share.getShareId()
                      << " worker=" << session->user_identity
                      << " unallocated funds prohibited: claimed=" << payout_total_sats
                      << " available=" << unallocated_reward << std::endl;
            return {stratum::capnp::ShareStatus::INVALID_COINBASE, "unallocated-funds-prohibited", false};
        }

        // 5. Construct Candidate Legacy Coinbase and compute Merkle Root
        std::vector<uint8_t> extranonce_vec(miner_extranonce.begin(), miner_extranonce.end());
        auto legacy_cb = stratum_local::assemble_legacy_coinbase(
            job.script_sig_prefix,
            session->extranonce_prefix,
            extranonce_vec,
            payout_outputs,
            job.required_outputs
        );

        auto cb_txid = stratum_local::sha256d(legacy_cb);
        auto merkle_root = stratum_local::fold_merkle_root(cb_txid, job.merkle_path);

        // 6. Assemble 80-byte header and compute hash
        auto header = stratum_local::assemble_block_header(
            share.getVersion(),
            job.prev_hash,
            merkle_root,
            share.getNtime(),
            job.nbits,
            share.getNonce()
        );

        auto header_hash = stratum_local::sha256d(header);

        // 7. Verify Proof-of-Work against Worker Target (with grace period) or Global Network Target
        auto net_target = stratum_local::target_from_nbits(job.nbits);
        auto vardiff = tcpServer.getVardiffEngine();
        bool meets_worker = false;
        if (vardiff) {
            meets_worker = vardiff->checkShareTarget(session->vardiff_state, header_hash, net_target);
        } else {
            meets_worker = stratum_local::check_target(header_hash, session->target);
        }
        bool meets_network = stratum_local::check_target(header_hash, net_target);
        if (!meets_worker && !meets_network) {
            double net_diff = stratum_local::difficulty_from_target(net_target);
            double diff_calc = stratum_local::difficulty_from_target(header_hash);
            bool is_pow_failure = (net_diff >= 1.0) ? (diff_calc < 1.0) : (diff_calc < net_diff * 0.1);
            if (is_pow_failure) {
                std::cout << "[SHARE REJECT] #" << share.getShareId()
                          << " worker=" << session->user_identity
                          << " PoW failure (diff=" << diff_calc << " < 1.0 cut-off)" << std::endl;
                return {stratum::capnp::ShareStatus::INVALID_POW, "pow-failure", false, std::nullopt};
            }

            std::cout << "[SHARE REJECT] #" << share.getShareId()
                      << " worker=" << session->user_identity
                      << " low-difficulty (diff=" << diff_calc << " < target="
                      << (vardiff ? session->vardiff_state.current_difficulty : 1.0) << ")" << std::endl;
            return {stratum::capnp::ShareStatus::LOW_DIFFICULTY, "low-difficulty", false, std::nullopt};
        }

        // 8. Assemble Extended Witness Coinbase for node verification / solution relay
        auto extended_cb = stratum_local::assemble_extended_coinbase(
            job.script_sig_prefix,
            session->extranonce_prefix,
            extranonce_vec,
            payout_outputs,
            job.required_outputs,
            job.witness_reserved
        );

        // 9. Consensus Pre-Validation Caching (BIP Section 5)
        auto val_key = stratum_local::compute_validation_key(job.job_id, session->session_id, payout_outputs);
        std::string val_key_hex = stratum_local::to_hex(val_key);

        bool needs_validation = false;
        {
            std::lock_guard<std::mutex> lock(val_mutex);
            if (validated_keys.find(val_key_hex) == validated_keys.end()) {
                needs_validation = true;
            }
        }

        if (needs_validation) {
            auto candidate_raw_block = stratum_local::assemble_raw_block(
                header,
                job.total_tx_count,
                extended_cb,
                job.raw_template_block,
                job.vtx1_offset
            );

            auto p = std::make_shared<std::promise<stratum_local::CheckBlockResult>>();
            auto future = p->get_future();
            {
                std::lock_guard<std::mutex> lock(sub_mutex);
                pending_validations.push_back({std::move(candidate_raw_block), p});
            }
            if (future.wait_for(std::chrono::seconds(2)) == std::future_status::ready) {
                auto check_res = future.get();
                if (!check_res.valid) {
                    std::cout << "[PRE-VALIDATION REJECT] " << check_res.reason << " (" << check_res.debug << ")" << std::endl;
                    return {stratum::capnp::ShareStatus::INVALID_COINBASE, "consensus-invalid: " + check_res.reason, false, std::nullopt};
                }
                std::lock_guard<std::mutex> lock(val_mutex);
                validated_keys.insert(val_key_hex);
            }
        }

        // 10. Check if Share Meets Global Network Target and evaluate Vardiff retarget
        std::optional<std::array<uint8_t, 32>> new_target_opt;
        if (vardiff) {
            new_target_opt = vardiff->recordShare(session->vardiff_state, net_target);
            if (new_target_opt.has_value()) {
                session->target = *new_target_opt;
                std::cout << "[VARDIFF] Worker " << session->user_identity << " (session " << session->session_id
                          << ") retargeted to diff " << session->vardiff_state.current_difficulty << std::endl;
            }
        }

        if (meets_network) {
            auto p = std::make_shared<std::promise<bool>>();
            auto future = p->get_future();
            {
                std::lock_guard<std::mutex> lock(sub_mutex);
                pending_submissions.push_back({share.getVersion(), share.getNtime(), share.getNonce(), extended_cb, p});
            }
            if (future.wait_for(std::chrono::seconds(2)) == std::future_status::ready) {
                bool relayed = future.get();
                if (relayed) {
                    std::cout << "🏆 [WINNING BLOCK] Solution accepted by Bitcoin Core and relayed to P2P network!" << std::endl;
                    return {stratum::capnp::ShareStatus::ACCEPTED, "block-accepted", true, new_target_opt};
                }
            }
        }

        std::cout << "[SHARE ACCEPTED] #" << share.getShareId()
                  << " worker=" << session->user_identity
                  << " job=" << job_id
                  << " nonce=0x" << std::hex << share.getNonce() << std::dec
                  << " diff=" << (vardiff ? session->vardiff_state.current_difficulty : 1.0)
                  << (meets_network ? " [MEETS NETWORK TARGET]" : "")
                  << std::endl;

        return {stratum::capnp::ShareStatus::ACCEPTED, "valid-share", false, new_target_opt};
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
        uint32_t last_height = 0;
        std::array<uint8_t, 32> last_prev_hash{};

        while (g_running.load()) {
            // 1. Process any pending block pre-validations
            {
                std::vector<ValidationTask> vals;
                {
                    std::lock_guard<std::mutex> lock(sub_mutex);
                    if (!pending_validations.empty()) {
                        vals = std::move(pending_validations);
                        pending_validations.clear();
                    }
                }
                for (auto& v : vals) {
                    auto res = miningClient.checkBlock(v.block, /*check_pow=*/false);
                    v.promise->set_value(res);
                }
            }

            // 2. Process any pending winning block submissions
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
                        last_height = job_opt->height;
                        last_prev_hash = job_opt->prev_hash;
                        {
                            std::lock_guard<std::mutex> lock(jobs_mutex);
                            active_jobs[job_opt->job_id] = *job_opt;
                            if (active_jobs.size() > 20) {
                                active_jobs.erase(active_jobs.begin());
                            }
                        }
                        auto job_bytes = serialize_job(*job_opt);
                        std::cout << "[IPC] Initial block template: height=" << job_opt->height
                                  << " reward=" << job_opt->block_reward_remaining << " sats ("
                                  << job_bytes.size() << " bytes)" << std::endl;
                        tcpServer.setNetworkTarget(stratum_local::target_from_nbits(job_opt->nbits));
                        tcpServer.queueBroadcast(job_bytes);
                    }
                } else {
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                    continue;
                }
            }

            // Stream new templates as blockchain tip advances or fees increase by >= 50k sats
            // If neither occurs within 25s, waitNext returns nullopt (timeout), triggering keep-alive refresh
            auto next_job = miningClient.waitNext(25.0, 50000);
            if (next_job) {
                bool is_new_tip = (next_job->height != last_height || next_job->prev_hash != last_prev_hash);
                next_job->clean_jobs = is_new_tip;
                last_height = next_job->height;
                last_prev_hash = next_job->prev_hash;

                {
                    std::lock_guard<std::mutex> lock(jobs_mutex);
                    active_jobs[next_job->job_id] = *next_job;
                    if (next_job->clean_jobs) {
                        for (auto it = active_jobs.begin(); it != active_jobs.end();) {
                            if (it->first < next_job->job_id) {
                                it = active_jobs.erase(it);
                            } else {
                                ++it;
                            }
                        }
                    }
                }
                auto job_bytes = serialize_job(*next_job);
                std::cout << "[IPC] Template update received: height=" << next_job->height
                          << (is_new_tip ? " (NEW BLOCK TIP)" : " (FEE INCREASE >= 50k sats)") << std::endl;
                tcpServer.setNetworkTarget(stratum_local::target_from_nbits(next_job->nbits));
                tcpServer.queueBroadcast(job_bytes);
            } else if (miningClient.isConnected()) {
                // Timeout (25s expired): Neither tip changed nor did fees rise by 50k sats.
                // Pull a fresh block template to refresh timestamp and mempool, and broadcast with clean_jobs = false.
                // This keeps miner pipelines active and resets the 60s miner watchdog!
                auto fresh_job = miningClient.createNewBlock();
                if (fresh_job) {
                    fresh_job->clean_jobs = false;
                    {
                        std::lock_guard<std::mutex> lock(jobs_mutex);
                        active_jobs[fresh_job->job_id] = *fresh_job;
                        if (active_jobs.size() > 20) {
                            active_jobs.erase(active_jobs.begin());
                        }
                    }
                    auto job_bytes = serialize_job(*fresh_job);
                    tcpServer.queueBroadcast(job_bytes);
                    std::cout << "[IPC] Periodic watchdog refresh broadcasted: height=" << fresh_job->height
                              << " job_id=" << fresh_job->job_id
                              << " reward=" << fresh_job->block_reward_remaining << " sats" << std::endl;
                }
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

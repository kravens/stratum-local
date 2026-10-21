#include "stratum-local/sv1_upstream.h"
#include <sstream>
#include <iomanip>

namespace stratum_local {

namespace {

std::string hex32(uint32_t val) {
    std::ostringstream ss;
    ss << std::hex << std::setfill('0') << std::setw(8) << val;
    return ss.str();
}

} // anonymous namespace

Sv1UpstreamBridge::Sv1UpstreamBridge(
    kj::AsyncIoContext& context,
    Sv1UpstreamConfig config)
    : m_context(context),
      m_config(std::move(config)),
      m_next_req_id(100) {}

kj::Promise<void> Sv1UpstreamBridge::start() {
    m_tcp_server = std::make_unique<StratumTcpServer>(m_config.listen_port);
    m_tcp_server->setTimer(&m_context.provider->getTimer());

    m_tcp_server->setAsyncShareCallback(
        [this](const stratum::capnp::SubmitShare::Reader& share, std::shared_ptr<ClientSession> session) {
            return handleDownstreamShare(share, session);
        });

    SL_LOG_INFO("[BRIDGE] Starting downstream server on "
                << m_config.listen_host << ":" << m_config.listen_port << "...");

    // Start listening downstream
    auto listen_promise = m_context.provider->getNetwork().parseAddress(m_config.listen_host.c_str(), m_config.listen_port)
        .then([this](kj::Own<kj::NetworkAddress> addr) {
            auto receiver = addr->listen();
            auto receiver_ptr = receiver.get();

            struct AcceptLoop {
                static kj::Promise<void> loop(StratumTcpServer& server, kj::ConnectionReceiver& r) {
                    return r.accept().then([&server, &r](kj::Own<kj::AsyncIoStream> stream) {
                        server.acceptSession(kj::mv(stream)).detach([](kj::Exception&&) {});
                        return loop(server, r);
                    });
                }
            };

            return AcceptLoop::loop(*m_tcp_server, *receiver_ptr).attach(kj::mv(receiver));
        });

    listen_promise.detach([](kj::Exception&& e) {
        SL_LOG_ERROR("[BRIDGE] Downstream listener failed: " << e.getDescription().cStr());
    });

    // Connect to upstream pool
    return connectPool();
}

kj::Promise<void> Sv1UpstreamBridge::connectPool() {
    SL_LOG_INFO("[BRIDGE] Connecting to upstream SV1 pool at "
                << m_config.pool_host << ":" << m_config.pool_port << "...");

    return m_context.provider->getNetwork().parseAddress(m_config.pool_host.c_str(), m_config.pool_port)
        .then([](kj::Own<kj::NetworkAddress> addr) {
            return addr->connect();
        })
        .then([this](kj::Own<kj::AsyncIoStream> stream) mutable -> kj::Promise<void> {
            m_pool_stream = kj::mv(stream);
            SL_LOG_INFO("[BRIDGE] Connected to upstream SV1 pool!");

            // Send mining.subscribe
            std::string sub_req = Sv1Protocol::format_subscribe_request(1, "stratum-sv1-proxy/0.1.0");
            return sendToPool(std::move(sub_req));
        })
        .then([this]() -> kj::Promise<void> {
            poolReadLoop().detach([](kj::Exception&& e) {
                SL_LOG_WARN("[BRIDGE] Pool reader disconnected: " << e.getDescription().cStr());
            });
            return kj::READY_NOW;
        })
        .catch_([this](kj::Exception&& e) -> kj::Promise<void> {
            SL_LOG_WARN("[BRIDGE] Pool connection failed: " << e.getDescription().cStr() << ". Retrying in 2s...");
            return m_context.provider->getTimer().afterDelay(2 * kj::SECONDS).then([this]() {
                return connectPool();
            });
        });
}

kj::Promise<void> Sv1UpstreamBridge::poolReadLoop() {
    if (!m_running.load() || m_pool_stream.get() == nullptr) {
        return kj::READY_NOW;
    }

    auto buffer = kj::heapArray<uint8_t>(1024);
    auto slice = buffer.asPtr();

    return m_pool_stream->read(slice.begin(), 1, slice.size()).then([this, buffer = kj::mv(buffer)](size_t amount) mutable -> kj::Promise<void> {
        if (amount == 0) {
            return KJ_EXCEPTION(DISCONNECTED, "Pool stream closed by remote");
        }

        m_read_buf.append(reinterpret_cast<const char*>(buffer.begin()), amount);

        size_t newline_pos = std::string::npos;
        while ((newline_pos = m_read_buf.find('\n')) != std::string::npos) {
            std::string line = m_read_buf.substr(0, newline_pos);
            m_read_buf.erase(0, newline_pos + 1);

            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (!line.empty()) {
                processPoolLine(std::move(line));
            }
        }

        return poolReadLoop();
    });
}

void Sv1UpstreamBridge::processPoolLine(std::string line) {
    Sv1Message msg;
    if (!Sv1Protocol::parse_line(line, msg)) {
        return;
    }

    if (msg.is_response) {
        if (msg.id == 1) {
            // Subscribe response
            Sv1SubscribeResult res;
            if (Sv1Protocol::parse_subscribe_response(msg, res)) {
                m_extranonce1 = res.extranonce1;
                m_extranonce2_size = res.extranonce2_size;
                SL_LOG_INFO("[BRIDGE] Pool subscribe accepted: extranonce1="
                            << to_hex(m_extranonce1) << " extranonce2_size="
                            << static_cast<int>(m_extranonce2_size));

                // Send authorize
                std::string auth_req = Sv1Protocol::format_authorize_request(2, m_config.user, m_config.pass);
                sendToPool(std::move(auth_req)).detach([](kj::Exception&&) {});
            }
        } else if (msg.id == 2) {
            SL_LOG_INFO("[BRIDGE] Authorized on pool as " << m_config.user);

        } else if (msg.id >= 100) {
            // Submit response
            uint64_t req_id = static_cast<uint64_t>(msg.id);
            PendingSubmit ps;
            bool found = false;
            {
                std::lock_guard<std::mutex> lock(m_submits_mutex);
                auto it = m_pending_submits.find(req_id);
                if (it != m_pending_submits.end()) {
                    ps = std::move(it->second);
                    m_pending_submits.erase(it);
                    found = true;
                }
            }

            if (found && ps.fulfiller) {
                StratumTcpServer::ShareResult sr;
                if (msg.result_bool) {
                    sr.status = stratum::capnp::ShareStatus::ACCEPTED;
                    sr.reason = "";
                } else {
                    if (msg.has_error && (msg.error_code == 21 || msg.error_msg.find("stale") != std::string::npos)) {
                        sr.status = stratum::capnp::ShareStatus::STALE;
                    } else {
                        sr.status = stratum::capnp::ShareStatus::REJECTED;
                    }
                    sr.reason = msg.has_error ? msg.error_msg : "pool-rejected";
                }
                ps.fulfiller->fulfill(std::move(sr));
            }
        }

    } else if (msg.is_notification) {
        if (msg.method == Sv1Method::SET_DIFFICULTY) {
            if (!msg.params.empty()) {
                double diff = std::stod(msg.params[0]);
                auto target = target_from_difficulty(diff);
                m_tcp_server->setNetworkTarget(target);
                SL_LOG_INFO("[BRIDGE] Pool set difficulty: diff=" << diff);
            }

        } else if (msg.method == Sv1Method::NOTIFY) {
            Sv1NotifyParams notify;
            if (!Sv1Protocol::parse_notify_params(msg, notify)) {
                SL_LOG_WARN("[BRIDGE] Failed to parse pool mining.notify");
                return;
            }

            auto coinb1 = from_hex(notify.coinb1_hex);
            auto coinb2 = from_hex(notify.coinb2_hex);

            MiningJobData job;
            if (!CoinbaseSplitter::parse_coinb_to_job(coinb1, coinb2, m_extranonce1, m_extranonce2_size, job)) {
                SL_LOG_ERROR("[BRIDGE] Failed to parse coinb1/coinb2 into MiningJob");
                return;
            }

            char* end = nullptr;
            job.job_id = static_cast<uint32_t>(std::strtoul(notify.job_id.c_str(), &end, 16));
            if (job.job_id == 0) {
                job.job_id = static_cast<uint32_t>(std::strtoul(notify.job_id.c_str(), &end, 10));
            }

            auto ph_sv1 = from_hex(notify.prevhash_hex);
            if (ph_sv1.size() == 32) {
                sv1_prevhash_to_wire(std::span<const uint8_t, 32>(ph_sv1.data(), 32), job.prev_hash);
            }

            job.version = static_cast<uint32_t>(std::strtoul(notify.version_hex.c_str(), &end, 16));
            job.nbits = static_cast<uint32_t>(std::strtoul(notify.nbits_hex.c_str(), &end, 16));
            job.ntime = static_cast<uint32_t>(std::strtoul(notify.ntime_hex.c_str(), &end, 16));

            job.merkle_path.clear();
            for (const auto& branch_hex : notify.merkle_branches_hex) {
                auto b_bytes = from_hex(branch_hex);
                if (b_bytes.size() == 32) {
                    std::array<uint8_t, 32> b_arr{};
                    std::memcpy(b_arr.data(), b_bytes.data(), 32);
                    job.merkle_path.push_back(b_arr);
                }
            }

            // Build Cap'n Proto MiningJob frame
            ::capnp::MallocMessageBuilder builder;
            auto root = builder.initRoot<stratum::capnp::StratumMessage>();
            auto mj = root.initMiningJob();
            mj.setJobId(job.job_id);
            mj.setJobPrefix(0);
            mj.setCoinbaseVersion(job.coinbase_version);
            mj.setCoinbaseSequence(job.coinbase_sequence);
            mj.setCoinbaseLockTime(job.coinbase_lock_time);
            mj.setVersion(job.version);
            mj.setPrevHash(capnp::Data::Reader(job.prev_hash.data(), 32));
            mj.setNbits(job.nbits);
            mj.setNtime(job.ntime);
            mj.setHeight(job.height);
            mj.setScriptSigHead(capnp::Data::Reader(job.script_sig_head.data(), job.script_sig_head.size()));
            mj.setScriptSigTail(capnp::Data::Reader(job.script_sig_tail.data(), job.script_sig_tail.size()));
            mj.setTemplateVouts(capnp::Data::Reader(job.template_vouts.data(), job.template_vouts.size()));
            mj.setTemplateVoutCount(job.template_vout_count);
            mj.setUnallocatedSats(0);
            mj.setGraffitiBudget(job.graffiti_budget);
            mj.setCoinbaseWeightBudget(0);

            std::vector<uint8_t> mp_bytes;
            mp_bytes.reserve(job.merkle_path.size() * 32);
            for (const auto& branch : job.merkle_path) {
                mp_bytes.insert(mp_bytes.end(), branch.begin(), branch.end());
            }
            mj.setMerklePath(capnp::Data::Reader(mp_bytes.data(), mp_bytes.size()));

            auto words = capnp::messageToFlatArray(builder);
            auto bytes = words.asBytes();
            std::vector<uint8_t> frame_bytes(bytes.begin(), bytes.end());

            m_tcp_server->queueBroadcast(std::move(frame_bytes));
            m_tcp_server->processPendingBroadcasts();

            SL_LOG_INFO("[BRIDGE] Broadcasted MiningJob to downstream miners: id="
                        << job.job_id << " clean=" << (notify.clean_jobs ? "true" : "false"));
        }
    }
}

kj::Promise<StratumTcpServer::ShareResult> Sv1UpstreamBridge::handleDownstreamShare(
    const stratum::capnp::SubmitShare::Reader& share,
    std::shared_ptr<ClientSession> session) {

    uint32_t worker_nonce = share.getWorkerNonce();
    std::vector<uint8_t> en2_vec;
    en2_vec.reserve(m_extranonce2_size);
    en2_vec.push_back(static_cast<uint8_t>(worker_nonce & 0xff));
    en2_vec.push_back(static_cast<uint8_t>((worker_nonce >> 8) & 0xff));
    en2_vec.push_back(static_cast<uint8_t>((worker_nonce >> 16) & 0xff));
    en2_vec.push_back(static_cast<uint8_t>((worker_nonce >> 24) & 0xff));

    if (m_extranonce2_size <= 4) {
        en2_vec.resize(m_extranonce2_size);
    } else {
        auto graf = share.getGraffiti();
        size_t extra_needed = m_extranonce2_size - 4;
        size_t copy_len = std::min<size_t>(graf.size(), extra_needed);
        en2_vec.insert(en2_vec.end(), graf.begin(), graf.begin() + copy_len);
        if (en2_vec.size() < m_extranonce2_size) {
            en2_vec.resize(m_extranonce2_size, 0x00);
        }
    }

    std::string en2_hex = to_hex(en2_vec);
    std::string job_id_hex = hex32(share.getJobId());
    std::string ntime_hex = hex32(share.getNtime());
    std::string nonce_hex = hex32(share.getNonce());
    std::string ver_hex = (share.getVersion() != 0) ? hex32(share.getVersion()) : "";

    auto paf = kj::newPromiseAndFulfiller<StratumTcpServer::ShareResult>();

    uint64_t req_id = 0;
    {
        std::lock_guard<std::mutex> lock(m_submits_mutex);
        req_id = m_next_req_id++;
        m_pending_submits[req_id] = PendingSubmit{session->session_id, share.getShareId(), kj::mv(paf.fulfiller)};
    }

    std::string submit_req = Sv1Protocol::format_submit_request(
        req_id, m_config.user, job_id_hex, en2_hex, ntime_hex, nonce_hex, ver_hex);

    sendToPool(std::move(submit_req)).detach([](kj::Exception&&) {});

    return kj::mv(paf.promise);
}

kj::Promise<void> Sv1UpstreamBridge::sendToPool(std::string msg) {
    if (m_pool_stream.get() == nullptr) {
        return kj::READY_NOW;
    }
    size_t len = msg.size();
    auto buffer = kj::heapArray<char>(len);
    std::memcpy(buffer.begin(), msg.data(), len);
    auto slice = buffer.asPtr();

    return m_pool_stream->write(slice.begin(), slice.size()).attach(kj::mv(buffer));
}

} // namespace stratum_local

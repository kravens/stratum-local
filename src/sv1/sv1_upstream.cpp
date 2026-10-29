#include "stratum-local/sv1_upstream.h"
#include <sstream>
#include <iomanip>
#include <unistd.h>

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
      m_next_req_id(100) {
    m_version_rolling_mask = m_config.version_rolling_mask;
}

kj::Promise<void> Sv1UpstreamBridge::start() {
    auto listen_ep = m_config.effective_listen_endpoint();
    m_tcp_server = std::make_unique<StratumTcpServer>(listen_ep.port);
    init_stratum_server(*m_tcp_server, {
        .server_identity = m_config.identity,
        .server_agent = m_config.server_agent,
        .timer = &m_context.provider->getTimer(),
        .enable_mining_ticker = true,
        .init_default_slicer = false,
    });

    m_tcp_server->setAsyncShareCallback(
        [this](const stratum::capnp::SubmitShare::Reader& share, std::shared_ptr<ClientSession> session) {
            return handleDownstreamShare(share, session);
        });

    SL_LOG_INFO("[NET] Listening: peer=" << listen_ep.to_string() << " role=stratum-local");

    // Start listening downstream
    auto listen_promise = listen_ep.listen(m_context)
        .then([this](kj::Own<kj::ConnectionReceiver> receiver) {
            auto receiver_ptr = receiver.get();
            return runServerAcceptLoop(*receiver_ptr, *m_tcp_server).attach(kj::mv(receiver));
        });

    listen_promise.detach([](kj::Exception&& e) {
        SL_LOG_ERROR("[NET] Downstream listener failed: " << e.getDescription().cStr());
    });

    // Connect to upstream pool
    return connectPool();
}

kj::Promise<void> Sv1UpstreamBridge::connectPool() {
    auto pool_ep = m_config.effective_pool_endpoint();
    SL_LOG_INFO("[UPSTREAM] Connecting: peer=" << pool_ep.to_string());

    return pool_ep.connect(m_context)
        .then([this](kj::Own<kj::AsyncIoStream> stream) mutable -> kj::Promise<void> {
            m_pool_stream = kj::mv(stream);
            SL_LOG_INFO("[UPSTREAM] Connected: peer=" << m_config.effective_pool_endpoint().to_string());

            // Send mining.subscribe
            std::string sub_req = Sv1Protocol::format_subscribe_request(1, "stratum-sv1-pool-proxy/0.1.0");
            return sendToPool(std::move(sub_req));
        })
        .then([this]() -> kj::Promise<void> {
            poolReadLoop().detach([this](kj::Exception&& e) {
                // Teardown cancels the pending read; that is not a failure.
                if (m_running.load()) {
                    SL_LOG_WARN("[UPSTREAM] " << m_config.effective_pool_endpoint().to_string()
                                << " disconnected: " << e.getDescription().cStr());
                }
            });
            return kj::READY_NOW;
        })
        .catch_([this](kj::Exception&& e) -> kj::Promise<void> {
            // Teardown cancels the pending connect; that is not a failure.
            if (!m_running.load()) return kj::READY_NOW;
            SL_LOG_WARN("[UPSTREAM] " << m_config.effective_pool_endpoint().to_string()
                        << " connection failed: " << e.getDescription().cStr() << ". Retrying in 2s...");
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
                SL_LOG_INFO("[UPSTREAM] Pool subscribe accepted: extranonce1="
                            << to_hex(m_extranonce1) << " extranonce2_size="
                            << static_cast<int>(m_extranonce2_size));

                // Send authorize
                std::string auth_req = Sv1Protocol::format_authorize_request(2, m_config.user, m_config.pass);
                sendToPool(std::move(auth_req)).detach([](kj::Exception&&) {});
            }
        } else if (msg.id == 2) {
            SL_LOG_INFO("[UPSTREAM] Authorized on pool as " << m_config.user);

            // BIP 310 version rolling negotiation. Pools that do not implement it
            // simply reply with an error or a result without a mask.
            sendToPool(Sv1Protocol::format_configure_request(3, m_version_rolling_mask))
                .detach([](kj::Exception&&) {});

        } else if (msg.id == 3) {
            uint32_t mask = 0;
            uint32_t negotiated = 0;
            if (Sv1Protocol::parse_configure_response(msg, mask)) {
                // BIP 310 returns server_mask & miner_mask. Intersect with the
                // configured request so a wider or malformed pool mask cannot
                // grant downstream miners bits (such as the BIP 9 top tag)
                // that the bridge never offered.
                negotiated = mask & m_config.version_rolling_mask;
            }
            if (negotiated != 0) {
                m_version_rolling_mask = negotiated;
                SL_LOG_INFO("[UPSTREAM] Pool version rolling mask: 0x"
                            << std::hex << negotiated << std::dec);
            } else {
                SL_LOG_DEBUG("[UPSTREAM] Pool did not negotiate version rolling; using configured mask 0x"
                             << std::hex << m_version_rolling_mask << std::dec);
            }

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
                    m_tcp_server->recordAcceptedShare();
                } else {
                    if (msg.has_error && (msg.error_code == 21 || msg.error_msg.find("stale") != std::string::npos)) {
                        sr.status = stratum::capnp::ShareStatus::STALE;
                        sr.reason = "stale-job";
                    } else {
                        sr.status = stratum::capnp::ShareStatus::REJECTED;
                        sr.reason = "pool-rejected";
                    }
                    m_tcp_server->recordRejectedShare();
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
                SL_LOG_INFO("[UPSTREAM] Pool set difficulty: diff=" << diff);
            }

        } else if (msg.method == Sv1Method::NOTIFY) {
            Sv1NotifyParams notify;
            if (!Sv1Protocol::parse_notify_params(msg, notify)) {
                SL_LOG_WARN("[JOB] Failed to parse pool mining.notify");
                return;
            }

            auto coinb1 = from_hex(notify.coinb1_hex);
            auto coinb2 = from_hex(notify.coinb2_hex);

            MiningJobData job;
            if (!CoinbaseSplitter::parse_coinb_to_job(coinb1, coinb2, m_extranonce1, m_extranonce2_size, job)) {
                SL_LOG_ERROR("[JOB] Failed to parse coinb1/coinb2 into MiningJob");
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
            mj.setVersionRollingMask(m_version_rolling_mask);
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
            if (!job.template_graffiti.empty()) {
                mj.setTemplateGraffiti(capnp::Data::Reader(job.template_graffiti.data(), job.template_graffiti.size()));
            }
            mj.setTemplateVouts(capnp::Data::Reader(job.template_vouts.data(), job.template_vouts.size()));
            mj.setTemplateVoutCount(job.template_vout_count);
            mj.setUnallocatedSats(0);
            mj.setGraffitiBudget(job.graffiti_budget);
            mj.setScriptSigLen(job.script_sig_len);
            mj.setCoinbaseWeightBudget(0);
            uint16_t tx_count = job.merkle_path.empty()
                ? 1
                : (job.merkle_path.size() >= 15 ? 0x7fff : static_cast<uint16_t>(1U << job.merkle_path.size()));
            mj.setTxCount(tx_count);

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

            SL_LOG_INFO("[JOB] Broadcasting: id=" << job.job_id
                        << " clean=" << (notify.clean_jobs ? "true" : "false"));
        }
    }
}

kj::Promise<StratumTcpServer::ShareResult> Sv1UpstreamBridge::handleDownstreamShare(
    const stratum::capnp::SubmitShare::Reader& share,
    std::shared_ptr<ClientSession> session) {

    std::vector<uint8_t> full_en2;
    if (session && !session->session_extranonce.empty()) {
        full_en2.insert(full_en2.end(), session->session_extranonce.begin(), session->session_extranonce.end());
    }
    if (share.hasMinerExtranonce()) {
        auto en_data = share.getMinerExtranonce();
        if (session && !session->session_extranonce.empty() && en_data.size() >= session->session_extranonce.size() &&
            std::equal(session->session_extranonce.begin(), session->session_extranonce.end(), en_data.begin())) {
            full_en2.assign(en_data.begin(), en_data.end());
        } else {
            full_en2.insert(full_en2.end(), en_data.begin(), en_data.end());
        }
    }
    if (full_en2.size() < m_extranonce2_size) {
        full_en2.resize(m_extranonce2_size, 0x00);
    } else if (full_en2.size() > m_extranonce2_size) {
        full_en2.resize(m_extranonce2_size);
    }

    std::string en2_hex = to_hex(full_en2);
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

#define _GNU_SOURCE
#include "server_sv1.h"
#include "sv1_codec.h"
#include "merkle.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/eventfd.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <pthread.h>

#define MAX_EPOLL_EVENTS 64
#define RX_BUFFER_SIZE 8192

typedef struct sv1_client {
    int fd;
    char rx_buf[RX_BUFFER_SIZE];
    size_t rx_len;
    bool subscribed;
    bool authorized;
    uint8_t assigned_prefix[ZMQ_MAX_SCRIPTSIG_LEN];
    uint8_t assigned_prefix_len;
    uint8_t extranonce2_size;
    char username[64];
    uint8_t routing_id[8];
    worker_session_t *session;
    time_t last_seen;
    struct sv1_client *next;
} sv1_client_t;

struct server_sv1 {
    server_sv1_config_t config;
    session_table_t *sessions;
    template_cache_t *cache;
    vardiff_config_t vardiff_cfg;
    upstream_zmq_t *upstream;

    int listen_fd;
    int epoll_fd;
    int wakeup_fd;
    volatile bool running;
    pthread_t thread;

    pthread_mutex_t clients_lock;
    sv1_client_t *clients_head;
    size_t client_count;

    // Broadcast buffer for asynchronous notify dispatch
    pthread_mutex_t broadcast_lock;
    char broadcast_buf[SV1_MAX_LINE_LEN];
    size_t broadcast_len;

    // Telemetry counters
    uint64_t total_shares_accepted;
    uint64_t total_shares_rejected;
    uint64_t total_shares_stale;
    uint64_t total_shares_forwarded;
    uint64_t total_blocks_found;
};

static int set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags == -1) return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static void send_raw(int fd, const char *buf, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = write(fd, buf + sent, len - sent);
        if (n > 0) {
            sent += (size_t)n;
        } else if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                // For proxy simplicity in edge LAN, small writes typically complete instantly
                usleep(500);
                continue;
            }
            break;
        } else {
            break;
        }
    }
}

static void client_disconnect(server_sv1_t *server, sv1_client_t *client)
{
    if (!client) return;

    epoll_ctl(server->epoll_fd, EPOLL_CTL_DEL, client->fd, NULL);
    close(client->fd);

    pthread_mutex_lock(&server->clients_lock);
    sv1_client_t **curr = &server->clients_head;
    while (*curr) {
        if (*curr == client) {
            *curr = client->next;
            server->client_count--;
            break;
        }
        curr = &(*curr)->next;
    }
    pthread_mutex_unlock(&server->clients_lock);

    free(client);
}

static void handle_client_line(server_sv1_t *server, sv1_client_t *client, const char *line)
{
    client->last_seen = time(NULL);

    sv1_request_t req;
    if (!sv1_parse_request(line, &req)) {
        return;
    }

    char resp[SV1_MAX_LINE_LEN];
    size_t resp_len = 0;

    switch (req.method) {
        case SV1_METHOD_SUBSCRIBE: {
            // Allocate hierarchical extranonce1
            if (!client->subscribed) {
                // Generate 8-byte unique routing ID for session table
                uint32_t cfd = (uint32_t)client->fd;
                memcpy(client->routing_id, &cfd, 4);
                uint32_t now32 = (uint32_t)time(NULL);
                memcpy(client->routing_id + 4, &now32, 4);

                double initial_diff = (server->config.default_diff > 0.0) ? server->config.default_diff : 50.0;
                client->session = session_register_sv1(server->sessions,
                                                       client->routing_id, 8,
                                                       client->username,
                                                       1,
                                                       &server->vardiff_cfg,
                                                       initial_diff);
                if (client->session) {
                    client->assigned_prefix_len = client->session->assigned_prefix_len;
                    memcpy(client->assigned_prefix, client->session->assigned_prefix, client->assigned_prefix_len);
                    client->extranonce2_size = 4;
                } else {
                    client->assigned_prefix[0] = 0x01;
                    client->assigned_prefix[1] = 0x00;
                    client->assigned_prefix[2] = (uint8_t)((client->fd >> 8) & 0xff);
                    client->assigned_prefix[3] = (uint8_t)(client->fd & 0xff);
                    client->assigned_prefix_len = 4;
                    client->extranonce2_size = 4;
                }
                client->subscribed = true;
            }

            resp_len = sv1_format_subscribe_response(req.id_str, client->assigned_prefix,
                                                     client->assigned_prefix_len,
                                                     client->extranonce2_size, resp, sizeof(resp));
            if (resp_len > 0) {
                send_raw(client->fd, resp, resp_len);
            }
            break;
        }

        case SV1_METHOD_AUTHORIZE: {
            if (req.param_count >= 1 && req.params[0][0] != '\0') {
                size_t ulen = strlen(req.params[0]);
                if (ulen >= sizeof(client->username)) ulen = sizeof(client->username) - 1;
                memcpy(client->username, req.params[0], ulen);
                client->username[ulen] = '\0';
            }
            client->authorized = true;

            // 1. Send authorization ACK
            resp_len = sv1_format_authorize_response(req.id_str, true, resp, sizeof(resp));
            if (resp_len > 0) {
                send_raw(client->fd, resp, resp_len);
            }

            // 2. Send initial difficulty
            double cur_diff = (client->session) ? client->session->vardiff.current_diff :
                              ((server->config.default_diff > 0.0) ? server->config.default_diff : 50.0);
            resp_len = sv1_format_set_difficulty(cur_diff, resp, sizeof(resp));
            if (resp_len > 0) {
                send_raw(client->fd, resp, resp_len);
            }

            // 3. Send latest candidate job
            cached_template_t tmpl;
            if (template_cache_get_latest(server->cache, &tmpl)) {
                resp_len = sv1_format_notify(&tmpl, true, resp, sizeof(resp));
                if (resp_len > 0) {
                    send_raw(client->fd, resp, resp_len);
                }
            }
            break;
        }

        case SV1_METHOD_SUGGEST_DIFFICULTY: {
            if (req.param_count >= 1 && client->session) {
                double sdiff = atof(req.params[0]);
                if (sdiff >= server->vardiff_cfg.min_difficulty && sdiff <= server->vardiff_cfg.max_difficulty) {
                    client->session->vardiff.current_diff = sdiff;
                    client->session->vardiff.next_diff = sdiff;
                    resp_len = sv1_format_set_difficulty(sdiff, resp, sizeof(resp));
                    if (resp_len > 0) {
                        send_raw(client->fd, resp, resp_len);
                    }
                }
            }
            break;
        }

        case SV1_METHOD_CONFIGURE: {
            // Version-rolling negotiation: acknowledge cleanly
            resp_len = snprintf(resp, sizeof(resp),
                "{\"id\":%s,\"result\":{\"version-rolling\":true,\"version-rolling.mask\":\"1fffe000\"},\"error\":null}\n",
                (req.id_str[0]) ? req.id_str : "null");
            if (resp_len > 0) {
                send_raw(client->fd, resp, resp_len);
            }
            break;
        }

        case SV1_METHOD_SUBMIT: {
            if (req.param_count < 5) {
                resp_len = sv1_format_submit_response(req.id_str, false, 20, "Invalid submit parameter count", resp, sizeof(resp));
                send_raw(client->fd, resp, resp_len);
                break;
            }

            // params: [0: user, 1: job_id, 2: extranonce2, 3: ntime, 4: nonce, (optional) 5: version_bits]
            uint32_t job_id = 0;
            if (sscanf(req.params[1], "%x", &job_id) != 1) {
                sscanf(req.params[1], "%u", &job_id);
            }

            cached_template_t tmpl;
            bool found = template_cache_find(server->cache, job_id, &tmpl);
            if (!found) {
                server->total_shares_stale++;
                if (client->session) client->session->shares_stale++;
                resp_len = sv1_format_submit_response(req.id_str, false, 21, "Job not found (stale)", resp, sizeof(resp));
                send_raw(client->fd, resp, resp_len);
                break;
            }

            // Parse extranonce2
            uint8_t en2_bin[16];
            size_t en2_len = 0;
            if (!sv1_hex2bin(req.params[2], en2_bin, sizeof(en2_bin), &en2_len) || en2_len == 0) {
                server->total_shares_rejected++;
                if (client->session) client->session->shares_rejected++;
                resp_len = sv1_format_submit_response(req.id_str, false, 20, "Invalid extranonce2 format", resp, sizeof(resp));
                send_raw(client->fd, resp, resp_len);
                break;
            }

            // Splicing: assemble full coinbase transaction
            uint8_t full_cb[2048];
            size_t full_cb_len = sv1_build_coinbase(&tmpl, client->assigned_prefix, client->assigned_prefix_len,
                                                    en2_bin, en2_len, full_cb, sizeof(full_cb));
            if (full_cb_len == 0) {
                server->total_shares_rejected++;
                resp_len = sv1_format_submit_response(req.id_str, false, 20, "Coinbase synthesis overflow", resp, sizeof(resp));
                send_raw(client->fd, resp, resp_len);
                break;
            }

            // Economic Plane Verification (BIP Section 4.5.6 - Faithful Inheritance)
            if (tmpl.coinbase_suffix_len > 0) {
                size_t expected_offset = 42 + tmpl.bip34_len + client->assigned_prefix_len + en2_len;
                if (full_cb_len < expected_offset + tmpl.coinbase_suffix_len ||
                    memcmp(full_cb + expected_offset, tmpl.coinbase_suffix, tmpl.coinbase_suffix_len) != 0) {
                    server->total_shares_rejected++;
                    if (client->session) client->session->shares_rejected++;
                    resp_len = sv1_format_submit_response(req.id_str, false, 20, "Tampered coinbase suffix", resp, sizeof(resp));
                    send_raw(client->fd, resp, resp_len);
                    break;
                }
            }

            // Double SHA256 of coinbase
            uint8_t cb_txid[32];
            sha256d(full_cb, full_cb_len, cb_txid);

            // Fold Merkle branches
            uint8_t merkle_root[32];
            merkle_root_from_branches(cb_txid, (const uint8_t (*)[32])tmpl.merkle_branches, tmpl.branch_count, merkle_root);

            // Parse ntime, nonce, version
            uint32_t ntime = 0;
            uint32_t nonce = 0;
            sscanf(req.params[3], "%x", &ntime);
            sscanf(req.params[4], "%x", &nonce);

            uint32_t sub_version = tmpl.version;
            if (req.param_count >= 6 && req.params[5][0] != '\0') {
                uint32_t vbits = 0;
                sscanf(req.params[5], "%x", &vbits);
                sub_version = (tmpl.version & ~tmpl.version_mask) | (vbits & tmpl.version_mask);
            }

            // PoW Evaluation
            double measured_diff = 0.0;
            bool block_found = false;
            uint8_t hash[32];
            double worker_target = (client->session) ? client->session->vardiff.current_diff :
                                   ((server->config.default_diff > 0.0) ? server->config.default_diff : 50.0);

            evaluate_header_nonce(sub_version, tmpl.prev_hash, merkle_root,
                                  ntime, tmpl.nbits, nonce,
                                  worker_target, &measured_diff, &block_found, hash);

            if (measured_diff >= worker_target) {
                // Accepted share!
                server->total_shares_accepted++;
                if (client->session) {
                    client->session->shares_accepted++;

                    // Evaluate local vardiff retargeting
                    bool retargeted = vardiff_record_share(&server->vardiff_cfg, &client->session->vardiff, time(NULL));
                    if (retargeted) {
                        resp_len = sv1_format_set_difficulty(client->session->vardiff.next_diff, resp, sizeof(resp));
                        if (resp_len > 0) {
                            send_raw(client->fd, resp, resp_len);
                        }
                    }
                }

                // Upstream relay: forward if candidate block found or meets upstream diff
                if (block_found || measured_diff >= tmpl.share_diff) {
                    if (block_found) {
                        server->total_blocks_found++;
                    }
                    server->total_shares_forwarded++;
                    if (client->session) client->session->shares_forwarded_upstream++;

                    if (server->upstream) {
                        size_t submit_size = ZMQ_SUBMIT_WIRE_SIZE(full_cb_len);
                        zmq_submit_packet_t *sub_pkt = calloc(1, submit_size);
                        if (sub_pkt) {
                            sub_pkt->topic = ZMQ_TOPIC_SUBMIT;
                            sub_pkt->job_id = tmpl.job_id;
                            sub_pkt->nonce = nonce;
                            sub_pkt->ntime = ntime;
                            sub_pkt->version = sub_version;
                            sub_pkt->coinbase_len = (uint16_t)full_cb_len;
                            memcpy(sub_pkt->coinbase_tx, full_cb, full_cb_len);

                            upstream_zmq_submit_solution(server->upstream, sub_pkt, submit_size);
                            free(sub_pkt);
                        }
                    }
                }

                resp_len = sv1_format_submit_response(req.id_str, true, 0, NULL, resp, sizeof(resp));
                send_raw(client->fd, resp, resp_len);
            } else {
                // Low difficulty share
                server->total_shares_rejected++;
                if (client->session) client->session->shares_rejected++;
                resp_len = sv1_format_submit_response(req.id_str, false, 23, "Low difficulty share", resp, sizeof(resp));
                send_raw(client->fd, resp, resp_len);
            }
            break;
        }

        default:
            break;
    }
}

static void *sv1_worker_thread(void *arg)
{
    server_sv1_t *server = (server_sv1_t *)arg;
    struct epoll_event events[MAX_EPOLL_EVENTS];

    while (server->running) {
        int nfds = epoll_wait(server->epoll_fd, events, MAX_EPOLL_EVENTS, 100);
        if (nfds < 0) {
            if (errno == EINTR) continue;
            break;
        }

        for (int i = 0; i < nfds; i++) {
            if (events[i].data.fd == server->listen_fd) {
                // Accept new clients
                while (1) {
                    struct sockaddr_in client_addr;
                    socklen_t addr_len = sizeof(client_addr);
                    int cfd = accept4(server->listen_fd, (struct sockaddr *)&client_addr, &addr_len, SOCK_NONBLOCK);
                    if (cfd < 0) {
                        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                        break;
                    }

                    int nodelay = 1;
                    setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

                    sv1_client_t *c = calloc(1, sizeof(sv1_client_t));
                    if (!c) {
                        close(cfd);
                        continue;
                    }
                    c->fd = cfd;
                    c->last_seen = time(NULL);

                    struct epoll_event ev;
                    ev.events = EPOLLIN | EPOLLRDHUP | EPOLLET;
                    ev.data.ptr = c;
                    epoll_ctl(server->epoll_fd, EPOLL_CTL_ADD, cfd, &ev);

                    pthread_mutex_lock(&server->clients_lock);
                    c->next = server->clients_head;
                    server->clients_head = c;
                    server->client_count++;
                    pthread_mutex_unlock(&server->clients_lock);
                }
            } else if (events[i].data.fd == server->wakeup_fd) {
                // Broadcast wakeup event
                uint64_t val = 0;
                ssize_t s = read(server->wakeup_fd, &val, sizeof(val));
                (void)s;

                char broadcast_copy[SV1_MAX_LINE_LEN];
                size_t broadcast_copy_len = 0;

                pthread_mutex_lock(&server->broadcast_lock);
                if (server->broadcast_len > 0) {
                    memcpy(broadcast_copy, server->broadcast_buf, server->broadcast_len);
                    broadcast_copy_len = server->broadcast_len;
                    server->broadcast_len = 0;
                }
                pthread_mutex_unlock(&server->broadcast_lock);

                if (broadcast_copy_len > 0) {
                    pthread_mutex_lock(&server->clients_lock);
                    sv1_client_t *c = server->clients_head;
                    while (c) {
                        if (c->authorized) {
                            send_raw(c->fd, broadcast_copy, broadcast_copy_len);
                        }
                        c = c->next;
                    }
                    pthread_mutex_unlock(&server->clients_lock);
                }
            } else {
                // Client I/O
                sv1_client_t *c = (sv1_client_t *)events[i].data.ptr;
                if (!c) continue;

                if (events[i].events & (EPOLLERR | EPOLLHUP | EPOLLRDHUP)) {
                    client_disconnect(server, c);
                    continue;
                }

                if (events[i].events & EPOLLIN) {
                    bool disconnected = false;
                    while (1) {
                        ssize_t n = read(c->fd, c->rx_buf + c->rx_len, RX_BUFFER_SIZE - 1 - c->rx_len);
                        if (n > 0) {
                            c->rx_len += (size_t)n;
                            c->rx_buf[c->rx_len] = '\0';

                            // Process complete \n delimited lines
                            char *line_start = c->rx_buf;
                            char *newline = NULL;
                            while ((newline = strchr(line_start, '\n')) != NULL) {
                                *newline = '\0';
                                handle_client_line(server, c, line_start);
                                line_start = newline + 1;
                            }

                            // Shift remaining partial line to beginning of buffer
                            size_t processed = (size_t)(line_start - c->rx_buf);
                            if (processed > 0) {
                                size_t remaining = c->rx_len - processed;
                                memmove(c->rx_buf, line_start, remaining);
                                c->rx_len = remaining;
                                c->rx_buf[c->rx_len] = '\0';
                            }

                            if (c->rx_len >= RX_BUFFER_SIZE - 1) {
                                // Line too long, reset buffer
                                c->rx_len = 0;
                            }
                        } else if (n < 0) {
                            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                            client_disconnect(server, c);
                            disconnected = true;
                            break;
                        } else {
                            // Client closed connection
                            client_disconnect(server, c);
                            disconnected = true;
                            break;
                        }
                    }
                    if (disconnected) continue;
                }
            }
        }
    }
    return NULL;
}

server_sv1_t *server_sv1_create(const server_sv1_config_t *cfg,
                                session_table_t *sessions,
                                template_cache_t *cache,
                                const vardiff_config_t *vcfg,
                                upstream_zmq_t *upstream)
{
    if (!cfg || !sessions || !cache) return NULL;

    server_sv1_t *server = calloc(1, sizeof(server_sv1_t));
    if (!server) return NULL;

    server->config = *cfg;
    if (server->config.port == 0) server->config.port = SV1_DEFAULT_PORT;
    if (server->config.bind_addr[0] == '\0') strncpy(server->config.bind_addr, "0.0.0.0", sizeof(server->config.bind_addr) - 1);

    server->sessions = sessions;
    server->cache = cache;
    if (vcfg) server->vardiff_cfg = *vcfg;
    else vardiff_default_config(&server->vardiff_cfg);
    server->upstream = upstream;

    pthread_mutex_init(&server->clients_lock, NULL);
    pthread_mutex_init(&server->broadcast_lock, NULL);

    // Create listen socket
    server->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server->listen_fd < 0) {
        free(server);
        return NULL;
    }

    int opt = 1;
    setsockopt(server->listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    set_nonblocking(server->listen_fd);

    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons(server->config.port);
    inet_pton(AF_INET, server->config.bind_addr, &sin.sin_addr);

    if (bind(server->listen_fd, (struct sockaddr *)&sin, sizeof(sin)) < 0) {
        close(server->listen_fd);
        free(server);
        return NULL;
    }

    if (listen(server->listen_fd, 128) < 0) {
        close(server->listen_fd);
        free(server);
        return NULL;
    }

    server->epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    if (server->epoll_fd < 0) {
        close(server->listen_fd);
        free(server);
        return NULL;
    }

    struct epoll_event ev;
    ev.events = EPOLLIN;
    ev.data.fd = server->listen_fd;
    epoll_ctl(server->epoll_fd, EPOLL_CTL_ADD, server->listen_fd, &ev);

    server->wakeup_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (server->wakeup_fd >= 0) {
        ev.events = EPOLLIN;
        ev.data.fd = server->wakeup_fd;
        epoll_ctl(server->epoll_fd, EPOLL_CTL_ADD, server->wakeup_fd, &ev);
    }

    server->running = true;
    if (pthread_create(&server->thread, NULL, sv1_worker_thread, server) != 0) {
        close(server->wakeup_fd);
        close(server->epoll_fd);
        close(server->listen_fd);
        free(server);
        return NULL;
    }

    return server;
}

void server_sv1_destroy(server_sv1_t *server)
{
    if (!server) return;

    server->running = false;
    if (server->wakeup_fd >= 0) {
        uint64_t val = 1;
        ssize_t s = write(server->wakeup_fd, &val, sizeof(val));
        (void)s;
    }

    pthread_join(server->thread, NULL);

    pthread_mutex_lock(&server->clients_lock);
    sv1_client_t *c = server->clients_head;
    while (c) {
        sv1_client_t *next = c->next;
        close(c->fd);
        free(c);
        c = next;
    }
    server->clients_head = NULL;
    server->client_count = 0;
    pthread_mutex_unlock(&server->clients_lock);

    if (server->wakeup_fd >= 0) close(server->wakeup_fd);
    if (server->epoll_fd >= 0) close(server->epoll_fd);
    if (server->listen_fd >= 0) close(server->listen_fd);

    pthread_mutex_destroy(&server->broadcast_lock);
    pthread_mutex_destroy(&server->clients_lock);

    free(server);
}

void server_sv1_broadcast_job(server_sv1_t *server, const cached_template_t *tmpl, bool clean_jobs)
{
    if (!server || !tmpl) return;

    pthread_mutex_lock(&server->broadcast_lock);
    server->broadcast_len = sv1_format_notify(tmpl, clean_jobs, server->broadcast_buf, sizeof(server->broadcast_buf));
    pthread_mutex_unlock(&server->broadcast_lock);

    if (server->wakeup_fd >= 0) {
        uint64_t val = 1;
        ssize_t s = write(server->wakeup_fd, &val, sizeof(val));
        (void)s;
    }
}

uint64_t server_sv1_get_shares_accepted(server_sv1_t *server)  { return server ? server->total_shares_accepted : 0; }
uint64_t server_sv1_get_shares_rejected(server_sv1_t *server)  { return server ? server->total_shares_rejected : 0; }
uint64_t server_sv1_get_shares_stale(server_sv1_t *server)     { return server ? server->total_shares_stale : 0; }
uint64_t server_sv1_get_shares_forwarded(server_sv1_t *server) { return server ? server->total_shares_forwarded : 0; }
uint64_t server_sv1_get_blocks_found(server_sv1_t *server)     { return server ? server->total_blocks_found : 0; }
size_t   server_sv1_get_client_count(server_sv1_t *server)     { return server ? server->client_count : 0; }

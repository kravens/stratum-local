/**
 * Stratum-ZMQ: High-Efficiency Binary Mining Protocol
 * Canonical Wire Protocol Header
 *
 * All structures are tightly packed with little-endian byte ordering.
 * Standardized for standard C99/C11 and C++11 implementations.
 *
 * Reserved Fields Policy:
 * All 'reserved', 'reserved2' and 'reserved3' fields provide natural memory 
 * alignment and headroom for future protocol extensions. Senders MUST 
 * initialize all bytes in reserved fields to 0x00. Receivers MUST ignore 
 * non-zero values in reserved fields for forward compatibility.
 *
 * SPDX-License-Identifier: BSD-2-Clause OR CC0-1.0
 */

#ifndef ZMQ_PROTOCOL_H_
#define ZMQ_PROTOCOL_H_

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Protocol Version */
#define ZMQ_PROTOCOL_VERSION         1
#define ZMQ_STRATUM_PROTOCOL_VERSION ZMQ_PROTOCOL_VERSION

/* Message / Topic Identifiers (Lifecycle Order) */
#define ZMQ_TOPIC_REGISTER     0x01
#define ZMQ_TOPIC_REGISTER_ACK 0x02
#define ZMQ_TOPIC_JOB          0x03
#define ZMQ_TOPIC_SUBMIT       0x04
#define ZMQ_TOPIC_ACK          0x05
#define ZMQ_TOPIC_TARGET       0x06

/* Topic Aliases (Message IDs) */
#define ZMQ_MSG_REGISTER       ZMQ_TOPIC_REGISTER
#define ZMQ_MSG_REGISTER_ACK   ZMQ_TOPIC_REGISTER_ACK
#define ZMQ_MSG_JOB            ZMQ_TOPIC_JOB
#define ZMQ_MSG_SUBMIT         ZMQ_TOPIC_SUBMIT
#define ZMQ_MSG_ACK            ZMQ_TOPIC_ACK
#define ZMQ_MSG_TARGET         ZMQ_TOPIC_TARGET

/* Buffer and Field Bounds */
#define ZMQ_JOB_HEADER_SIZE         592
#define ZMQ_SUBMIT_HEADER_SIZE      24
#define ZMQ_MAX_MERKLE_BRANCHES     16
#define ZMQ_MAX_BIP34_LEN           6    /* Pre-serialized BIP 34 height buffer (covers block heights up to 4.29B) */
#define ZMQ_MAX_SCRIPTSIG_LEN       100  /* Maximum byte length for scriptSig / assigned_prefix buffer (consensus scriptSig ceiling) */
#define ZMQ_MIN_CB_SUBMIT_LEN       60   /* Minimum serialized legacy coinbase size in bytes */
#define ZMQ_MAX_COINBASE_LEN        1920 /* Upper buffer ceiling based on Core's default 8,000 reserved WU; dynamic template budget is advertised in job->max_coinbase_len */
#define ZMQ_MAX_USER_IDENTITY_LEN   128
#define ZMQ_MAX_STATUS_MESSAGE_LEN  64

/* Macros to compute exact wire length for dynamic transmission */
#define ZMQ_JOB_WIRE_SIZE(suffix_len) ((size_t)(ZMQ_JOB_HEADER_SIZE + (suffix_len)))
#define ZMQ_SUBMIT_WIRE_SIZE(cb_len)  ((size_t)(ZMQ_SUBMIT_HEADER_SIZE + (cb_len)))

#define ZMQ_PROTOCOL_VERSION      1

/* Registration ACK Status Codes */
#define ZMQ_REG_ACCEPTED          0
#define ZMQ_REG_REJECTED          1
#define ZMQ_REG_VERSION_MISMATCH  2

/* Share ACK Status Codes */
#define ZMQ_ACK_ACCEPTED          0
#define ZMQ_ACK_STALE             1
#define ZMQ_ACK_LOW_DIFF          2
#define ZMQ_ACK_DUPLICATE         3
#define ZMQ_ACK_REJECTED          4
#define ZMQ_ACK_BAD_POW           5
#define ZMQ_ACK_BAD_COINBASE      6
#define ZMQ_ACK_BAD_VERSION       7
#define ZMQ_ACK_BAD_TIME          8
#define ZMQ_ACK_INCONCLUSIVE      9

/* Default Listening Port */
#define ZMQ_DEFAULT_PORT          5555

/**
 * Message 0x01: Worker Registration (zmq_register_packet_t)
 * Fixed wire size: 144 bytes (naturally aligned, 8-byte aligned).
 * Transmitted upstream once upon connection handshake (not as periodic keepalive).
 */
typedef struct __attribute__((packed)) {
    uint8_t  topic;                                         /* 0x01 (ZMQ_TOPIC_REGISTER) */
    uint8_t  reserved;
    uint16_t protocol_version;                              /* Client protocol version (ZMQ_PROTOCOL_VERSION = 1) */
    uint32_t reserved2;
    uint64_t nominal_hashrate;                              /* Rated worker hashrate in Hashes/sec (LE, 0 = server default / solo) */
    char     user_identity[ZMQ_MAX_USER_IDENTITY_LEN];      /* Worker/user identifier (null-terminated string) */
} zmq_register_packet_t;

/**
 * Message 0x02: Registration Response (zmq_register_ack_packet_t)
 * Fixed wire size: 172 bytes (naturally aligned, 4-byte aligned).
 * Returned downstream to assign the session prefix (pool branding + worker routing prefix),
 * protocol version, and provide server banner or rejection reason.
 */
typedef struct __attribute__((packed)) {
    uint8_t  topic;                                         /* 0x02 (ZMQ_TOPIC_REGISTER_ACK) */
    uint8_t  status;                                        /* 0=ACCEPTED, 1=REJECTED, 2=VERSION_MISMATCH */
    uint16_t protocol_version;                              /* Negotiated or server protocol version (1) */
    uint8_t  reserved[2];
    uint8_t  max_scriptsig_len;                             /* Maximum scriptSig byte length (1 to ZMQ_MAX_SCRIPTSIG_LEN, 0 = 100) */
    uint8_t  assigned_prefix_len;                           /* Byte length of assigned_prefix (1 to ZMQ_MAX_SCRIPTSIG_LEN) */
    uint8_t  assigned_prefix[ZMQ_MAX_SCRIPTSIG_LEN];        /* Authoritative session prefix (pool tag + proxy routing + worker prefix) */
    char     status_message[ZMQ_MAX_STATUS_MESSAGE_LEN];    /* Server banner on success or error explanation on failure (null-terminated) */
} zmq_register_ack_packet_t;

/**
 * Message 0x03: Mining Job (zmq_job_packet_t)
 * Dynamic wire size: 592 + coinbase_suffix_len bytes (Maximum legal wire size <= 2512 bytes, naturally aligned).
 * Distributed downstream from pool/proxy to miners via ZMQ_PUB or ZMQ_ROUTER.
 * Contains pure candidate block template and Merkle tree material (independent of worker difficulty).
 */
typedef struct __attribute__((packed)) {
    uint8_t  topic;                                         /* 0x03 (ZMQ_TOPIC_JOB) */
    uint8_t  clean_jobs;                                    /* 1 = flush active miner work, 0 = stage for roll */
    uint16_t reserved;
    uint32_t job_id;                                        /* Monotonic template ID (little-endian) */
    uint8_t  prev_hash[32];                                 /* Previous block hash (consensus wire order, LE) */
    uint32_t nbits;                                         /* Network difficulty target (compact bits, LE) */
    uint32_t ntime;                                         /* Block header timestamp (LE) */
    uint32_t version;                                       /* Candidate block version (LE) */
    uint32_t version_mask;                                  /* BIP 320 version rolling mask (LE) */
    uint8_t  reserved2[7];
    uint8_t  branch_count;                                  /* Number of active Merkle branches (N <= 16, offset 63) */
    uint8_t  merkle_branches[ZMQ_MAX_MERKLE_BRANCHES][32];  /* Intermediate 32-byte dual-SHA256 hashes (512 bytes, 64B aligned) */
    uint32_t coinbase_version;                              /* Candidate coinbase tx version (almost universally 2) */
    uint16_t max_coinbase_len;                              /* Maximum allowable completed coinbase length (60 <= len <= 1920) */
    uint16_t coinbase_suffix_len;                           /* Length of valid coinbase_suffix bytes (<= 1920) */
    uint8_t  reserved3;
    uint8_t  bip34_len;                                     /* Byte length of valid bip34_bytes (currently 4, max 6) */
    uint8_t  bip34_bytes[ZMQ_MAX_BIP34_LEN];                /* Pre-serialized BIP 34 height (covers up to block 4.29B) */
    uint8_t  coinbase_suffix[ZMQ_MAX_COINBASE_LEN];         /* Maximum storage buffer for outputs, witness commitment, locktime (offset 592) */
} zmq_job_packet_t;

/**
 * Message 0x04: Share / Solution Submission (zmq_submit_packet_t)
 * Dynamic wire size: 24 + coinbase_len bytes (naturally aligned, typically ~225 to 275 bytes, bounded by ZMQ_MAX_COINBASE_LEN = 1920 bytes).
 * Transmitted upstream by miner to pool/proxy for share accounting, or forwarded
 * directly to Bitcoin Core -zmqsubmitsolution as a Compact Solution.
 * Contains the solved header parameters and the completed serialized coinbase transaction.
 */
typedef struct __attribute__((packed)) {
    uint8_t  topic;                                         /* 0x04 (ZMQ_TOPIC_SUBMIT) */
    uint8_t  reserved[3];
    uint32_t job_id;                                        /* Template ID being solved (LE) */
    uint32_t nonce;                                         /* Solved nonce (LE) */
    uint32_t ntime;                                         /* Block header timestamp used (LE) */
    uint32_t version;                                       /* Rolled block version (BIP 320, LE) */
    uint16_t reserved2;
    uint16_t coinbase_len;                                  /* Byte length of valid completed coinbase transaction (LE, <= 1920) */
    uint8_t  coinbase_tx[];                                 /* Completed serialized legacy coinbase transaction (wire format without witness) */
} zmq_submit_packet_t;

/**
 * Message 0x05: Share / Solution ACK (zmq_share_ack_packet_t)
 * Fixed wire size: 12 bytes (naturally aligned).
 * Transmitted downstream to acknowledge submission receipt and evaluation.
 */
typedef struct __attribute__((packed)) {
    uint8_t  topic;                                         /* 0x05 (ZMQ_TOPIC_ACK) */
    uint8_t  status;                                        /* 0=ACCEPTED, 1=STALE, 2=LOW_DIFF, 3=DUPLICATE, 4=REJECTED, 5=BAD_POW, 6=BAD_COINBASE, 7=BAD_VERSION, 8=BAD_TIME, 9=INCONCLUSIVE */
    uint16_t reserved;
    uint32_t job_id;                                        /* Acknowledged template ID (LE) */
    uint32_t nonce;                                         /* Acknowledged nonce (LE) */
} zmq_share_ack_packet_t;

/**
 * Message 0x06: Share Target Update (zmq_target_packet_t)
 * Fixed wire size: 36 bytes (4-byte aligned).
 * Pushed downstream over ZMQ_ROUTER to dynamically adjust a worker's share target.
 */
typedef struct __attribute__((packed)) {
    uint8_t  topic;                                         /* 0x06 (ZMQ_TOPIC_TARGET) */
    uint8_t  reserved[3];
    uint8_t  share_target[32];                              /* Authoritative worker share target */
} zmq_target_packet_t;

#ifdef __cplusplus
}
#endif

#endif /* ZMQ_PROTOCOL_H_ */

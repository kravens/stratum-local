#include "stratum-local/tls.h"

#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/bio.h>
#include <openssl/asn1.h>
#include <openssl/obj_mac.h>

#include <fstream>
#include <sstream>
#include <iomanip>
#include <iostream>
#include <cstring>

namespace stratum_local {

namespace {

bool generate_self_signed_cert(TlsCredentials& creds, std::string& err_msg) {
    EVP_PKEY* pkey = nullptr;
    EVP_PKEY_CTX* pctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
    if (!pctx) {
        err_msg = "failed to allocate OpenSSL EVP_PKEY_CTX";
        return false;
    }

    if (EVP_PKEY_keygen_init(pctx) <= 0 ||
        EVP_PKEY_CTX_set_rsa_keygen_bits(pctx, 2048) <= 0 ||
        EVP_PKEY_keygen(pctx, &pkey) <= 0) {
        EVP_PKEY_CTX_free(pctx);
        err_msg = "failed to generate RSA-2048 keypair";
        return false;
    }
    EVP_PKEY_CTX_free(pctx);

    X509* x509 = X509_new();
    if (!x509) {
        EVP_PKEY_free(pkey);
        err_msg = "failed to allocate OpenSSL X509";
        return false;
    }

    ASN1_INTEGER_set(X509_get_serialNumber(x509), 1);
    X509_gmtime_adj(X509_getm_notBefore(x509), 0);
    X509_gmtime_adj(X509_getm_notAfter(x509), 315360000L); // 10 years validity
    X509_set_pubkey(x509, pkey);

    X509_NAME* name = X509_get_subject_name(x509);
    X509_NAME_add_entry_by_txt(name, "C", MBSTRING_ASC, reinterpret_cast<const unsigned char*>("US"), -1, -1, 0);
    X509_NAME_add_entry_by_txt(name, "O", MBSTRING_ASC, reinterpret_cast<const unsigned char*>("Stratum Local"), -1, -1, 0);
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>("stratum-local"), -1, -1, 0);
    X509_set_issuer_name(x509, name);

    // Add Subject Alternative Names for local routing
    X509V3_CTX ext_ctx{};
    X509V3_set_ctx_nodb(&ext_ctx);
    X509V3_set_ctx(&ext_ctx, x509, x509, nullptr, nullptr, 0);
    char san_value[] = "DNS:localhost,IP:127.0.0.1";
    X509_EXTENSION* ext_san = X509V3_EXT_conf_nid(nullptr, &ext_ctx, NID_subject_alt_name, san_value);
    if (ext_san) {
        X509_add_ext(x509, ext_san, -1);
        X509_EXTENSION_free(ext_san);
    }

    if (X509_sign(x509, pkey, EVP_sha256()) <= 0) {
        X509_free(x509);
        EVP_PKEY_free(pkey);
        err_msg = "failed to sign X509 certificate";
        return false;
    }

    // Compute SHA-256 fingerprint
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int md_len = 0;
    if (X509_digest(x509, EVP_sha256(), md, &md_len)) {
        std::ostringstream oss;
        oss << "SHA256:";
        for (unsigned int i = 0; i < md_len; ++i) {
            if (i > 0) oss << ":";
            oss << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(md[i]);
        }
        creds.fingerprint_sha256 = oss.str();
    }

    // Export private key to PEM
    BIO* bio_key = BIO_new(BIO_s_mem());
    PEM_write_bio_PrivateKey(bio_key, pkey, nullptr, nullptr, 0, nullptr, nullptr);
    char* kdata = nullptr;
    long klen = BIO_get_mem_data(bio_key, &kdata);
    if (klen > 0 && kdata) {
        creds.key_pem.assign(kdata, static_cast<size_t>(klen));
    }
    BIO_free(bio_key);

    // Export certificate to PEM
    BIO* bio_cert = BIO_new(BIO_s_mem());
    PEM_write_bio_X509(bio_cert, x509);
    char* cdata = nullptr;
    long clen = BIO_get_mem_data(bio_cert, &cdata);
    if (clen > 0 && cdata) {
        creds.cert_pem.assign(cdata, static_cast<size_t>(clen));
    }
    BIO_free(bio_cert);

    X509_free(x509);
    EVP_PKEY_free(pkey);

    creds.is_self_signed = true;
    return true;
}

} // anonymous namespace

bool setup_tls_credentials(const ServerConfig& config, TlsCredentials& creds, std::string& err_msg) {
    if (!config.tls_cert_path.empty() || !config.tls_key_path.empty()) {
        if (config.tls_cert_path.empty()) {
            err_msg = "missing --tls-cert path (must provide both --tls-cert and --tls-key)";
            return false;
        }
        if (config.tls_key_path.empty()) {
            err_msg = "missing --tls-key path (must provide both --tls-cert and --tls-key)";
            return false;
        }

        std::ifstream cfile(config.tls_cert_path);
        if (!cfile.is_open()) {
            err_msg = "unable to open TLS certificate file: " + config.tls_cert_path;
            return false;
        }
        std::stringstream css;
        css << cfile.rdbuf();
        creds.cert_pem = css.str();

        std::ifstream kfile(config.tls_key_path);
        if (!kfile.is_open()) {
            err_msg = "unable to open TLS private key file: " + config.tls_key_path;
            return false;
        }
        std::stringstream kss;
        kss << kfile.rdbuf();
        creds.key_pem = kss.str();

        // Calculate fingerprint from certificate PEM
        BIO* bio = BIO_new_mem_buf(creds.cert_pem.data(), static_cast<int>(creds.cert_pem.size()));
        if (bio) {
            X509* x509 = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
            if (x509) {
                unsigned char md[EVP_MAX_MD_SIZE];
                unsigned int md_len = 0;
                if (X509_digest(x509, EVP_sha256(), md, &md_len)) {
                    std::ostringstream oss;
                    oss << "SHA256:";
                    for (unsigned int i = 0; i < md_len; ++i) {
                        if (i > 0) oss << ":";
                        oss << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(md[i]);
                    }
                    creds.fingerprint_sha256 = oss.str();
                }
                X509_free(x509);
            }
            BIO_free(bio);
        }

        creds.is_self_signed = false;
        return true;
    }

    return generate_self_signed_cert(creds, err_msg);
}

StratumTlsServerContext::StratumTlsServerContext(const TlsCredentials& creds)
    : m_private_key(kj::StringPtr(creds.key_pem.data(), creds.key_pem.size())),
      m_certificate(kj::StringPtr(creds.cert_pem.data(), creds.cert_pem.size())),
      m_keypair{m_private_key, m_certificate},
      m_tls_context([this]() {
          kj::TlsContext::Options options;
          options.defaultKeypair = m_keypair;
          return kj::TlsContext(kj::mv(options));
      }()) {
}

kj::Own<kj::ConnectionReceiver> StratumTlsServerContext::wrapPort(kj::Own<kj::ConnectionReceiver> port) {
    return m_tls_context.wrapPort(kj::mv(port));
}

kj::Promise<kj::Own<kj::AsyncIoStream>> StratumTlsServerContext::wrapServer(kj::Own<kj::AsyncIoStream> stream) {
    return m_tls_context.wrapServer(kj::mv(stream));
}

} // namespace stratum_local

#pragma once

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509v3.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <string>

namespace multipath_test {

class EphemeralCa final {
public:
    EphemeralCa() {
        const auto suffix = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        directory_ = std::filesystem::temp_directory_path() / ("openppp2-multipath-" + suffix);
        std::filesystem::create_directory(directory_);
        std::filesystem::permissions(directory_, std::filesystem::perms::owner_all,
            std::filesystem::perm_options::replace);
        ca_file_ = (directory_ / "ca.pem").string();
        certificate_file_ = (directory_ / "server.pem").string();
        key_file_ = (directory_ / "server.key").string();
        if (const char* previous = std::getenv("SSL_CERT_FILE")) {
            previous_ssl_cert_file_ = previous;
            had_previous_ssl_cert_file_ = true;
        }
        EVP_PKEY* ca_key = GenerateKey();
        EVP_PKEY* server_key = GenerateKey();
        X509* ca = MakeCertificate(ca_key, nullptr, nullptr, true);
        X509* server = MakeCertificate(server_key, ca, ca_key, false);
        if (!ca_key || !server_key || !ca || !server ||
            !WriteCertificate(ca_file_, ca) || !WriteCertificate(certificate_file_, server) ||
            !WritePrivateKey(key_file_, server_key)) {
            EVP_PKEY_free(ca_key);
            EVP_PKEY_free(server_key);
            X509_free(ca);
            X509_free(server);
            std::filesystem::remove_all(directory_);
            throw std::runtime_error("test certificate generation failed");
        }
        EVP_PKEY_free(ca_key);
        EVP_PKEY_free(server_key);
        X509_free(ca);
        X509_free(server);
        std::filesystem::permissions(key_file_, std::filesystem::perms::owner_read |
            std::filesystem::perms::owner_write, std::filesystem::perm_options::replace);
#if defined(_WIN32)
        _putenv_s("SSL_CERT_FILE", ca_file_.c_str());
#else
        setenv("SSL_CERT_FILE", ca_file_.c_str(), 1);
#endif
    }

    ~EphemeralCa() {
#if defined(_WIN32)
        _putenv_s("SSL_CERT_FILE", had_previous_ssl_cert_file_ ? previous_ssl_cert_file_.c_str() : "");
#else
        if (had_previous_ssl_cert_file_) setenv("SSL_CERT_FILE", previous_ssl_cert_file_.c_str(), 1);
        else unsetenv("SSL_CERT_FILE");
#endif
        std::filesystem::remove_all(directory_);
    }

    const std::string& CaFile() const noexcept { return ca_file_; }
    const std::string& CertificateFile() const noexcept { return certificate_file_; }
    const std::string& KeyFile() const noexcept { return key_file_; }

private:
    static EVP_PKEY* GenerateKey() {
        EVP_PKEY_CTX* context = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr);
        EVP_PKEY* key = nullptr;
        const bool ok = context && EVP_PKEY_keygen_init(context) > 0 &&
            EVP_PKEY_CTX_set_ec_paramgen_curve_nid(context, NID_X9_62_prime256v1) > 0 &&
            EVP_PKEY_keygen(context, &key) > 0;
        EVP_PKEY_CTX_free(context);
        if (!ok) { EVP_PKEY_free(key); return nullptr; }
        return key;
    }

    static bool AddExtension(X509* certificate, X509* issuer, int nid, const char* value) {
        X509V3_CTX context;
        X509V3_set_ctx(&context, issuer ? issuer : certificate, certificate, nullptr, nullptr, 0);
        X509_EXTENSION* extension = X509V3_EXT_conf_nid(nullptr, &context, nid, const_cast<char*>(value));
        if (!extension) return false;
        const bool ok = X509_add_ext(certificate, extension, -1) == 1;
        X509_EXTENSION_free(extension);
        return ok;
    }

    static X509* MakeCertificate(EVP_PKEY* key, X509* issuer, EVP_PKEY* issuer_key, bool is_ca) {
        if (!key) return nullptr;
        X509* certificate = X509_new();
        if (!certificate) return nullptr;
        X509_set_version(certificate, 2);
        ASN1_INTEGER_set(X509_get_serialNumber(certificate), is_ca ? 1 : 2);
        X509_gmtime_adj(X509_getm_notBefore(certificate), -60);
        X509_gmtime_adj(X509_getm_notAfter(certificate), 3600);
        X509_set_pubkey(certificate, key);
        X509_NAME* subject = X509_get_subject_name(certificate);
        X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_ASC,
            reinterpret_cast<const unsigned char*>(is_ca ? "OpenPPP2 Test CA" : "localhost"), -1, -1, 0);
        X509_set_issuer_name(certificate, issuer ? X509_get_subject_name(issuer) : subject);
        bool ok = AddExtension(certificate, issuer, NID_basic_constraints, is_ca ? "critical,CA:TRUE" : "critical,CA:FALSE");
        if (is_ca) ok = ok && AddExtension(certificate, issuer, NID_key_usage, "critical,keyCertSign,cRLSign");
        else ok = ok && AddExtension(certificate, issuer, NID_key_usage, "critical,digitalSignature,keyEncipherment") &&
            AddExtension(certificate, issuer, NID_ext_key_usage, "serverAuth") &&
            AddExtension(certificate, issuer, NID_subject_alt_name, "DNS:localhost");
        if (!ok || X509_sign(certificate, issuer_key ? issuer_key : key, EVP_sha256()) <= 0) {
            X509_free(certificate);
            return nullptr;
        }
        return certificate;
    }

    static bool WriteCertificate(const std::string& path, X509* certificate) {
        FILE* file = std::fopen(path.c_str(), "wb");
        if (!file) return false;
        bool ok = PEM_write_X509(file, certificate) == 1;
        std::fclose(file);
        return ok;
    }

    static bool WritePrivateKey(const std::string& path, EVP_PKEY* key) {
        FILE* file = std::fopen(path.c_str(), "wb");
        if (!file) return false;
        bool ok = PEM_write_PrivateKey(file, key, nullptr, nullptr, 0, nullptr, nullptr) == 1;
        std::fclose(file);
        return ok;
    }

    std::filesystem::path directory_;
    std::string ca_file_, certificate_file_, key_file_, previous_ssl_cert_file_;
    bool had_previous_ssl_cert_file_ = false;
};

}

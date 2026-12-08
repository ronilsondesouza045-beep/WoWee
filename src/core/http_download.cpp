#include "core/http_download.hpp"

#include "core/logger.hpp"
#include "network/net_platform.hpp"

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include <zlib.h>

#ifdef _WIN32
#include <windows.h>
#include <wincrypt.h>
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <string>

namespace wowee::core {
namespace {

namespace fs = std::filesystem;

#ifdef _WIN32
/// Copy the machine's trusted roots into `ctx`. Windows has no bundle file;
/// its roots live in the ROOT certificate store, which OpenSSL does not read.
void addWindowsRootStore(SSL_CTX* ctx) {
    HCERTSTORE store = CertOpenSystemStoreW(0, L"ROOT");
    if (store == nullptr) return;
    X509_STORE* trusted = SSL_CTX_get_cert_store(ctx);
    if (trusted == nullptr) {
        CertCloseStore(store, 0);
        return;
    }
    PCCERT_CONTEXT cert = nullptr;
    while ((cert = CertEnumCertificatesInStore(store, cert)) != nullptr) {
        const unsigned char* der = cert->pbCertEncoded;
        X509* parsed = d2i_X509(nullptr, &der, static_cast<long>(cert->cbCertEncoded));
        if (parsed != nullptr) {
            // A duplicate is reported as an error rather than ignored, and
            // leaving it queued makes the next real failure look like this one.
            X509_STORE_add_cert(trusted, parsed);
            ERR_clear_error();
            X509_free(parsed);
        }
    }
    CertCloseStore(store, 0);
}
#endif

struct ParsedUrl {
    bool tls = false;
    std::string host;
    std::string port;
    std::string path = "/";
};

std::string lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

bool parseUrl(const std::string& url, ParsedUrl& out, std::string* error) {
    const std::size_t scheme = url.find("://");
    if (scheme == std::string::npos) {
        *error = "no scheme in " + url;
        return false;
    }
    const std::string protocol = lower(url.substr(0, scheme));
    if (protocol == "https") {
        out.tls = true;
        out.port = "443";
    } else if (protocol == "http") {
        out.tls = false;
        out.port = "80";
    } else {
        *error = "unsupported scheme " + protocol;
        return false;
    }

    const std::size_t hostStart = scheme + 3;
    if (hostStart >= url.size()) {
        *error = "no host in " + url;
        return false;
    }
    std::size_t hostEnd;
    if (url[hostStart] == '[') {
        const std::size_t bracket = url.find(']', hostStart);
        if (bracket == std::string::npos) {
            *error = "unterminated IPv6 host";
            return false;
        }
        out.host = url.substr(hostStart + 1, bracket - hostStart - 1);
        hostEnd = bracket + 1;
    } else {
        hostEnd = url.find_first_of(":/", hostStart);
        if (hostEnd == std::string::npos) hostEnd = url.size();
        out.host = url.substr(hostStart, hostEnd - hostStart);
    }
    if (out.host.empty()) {
        *error = "empty host";
        return false;
    }
    if (hostEnd < url.size() && url[hostEnd] == ':') {
        const std::size_t portEnd = url.find('/', hostEnd);
        out.port = url.substr(hostEnd + 1,
                              (portEnd == std::string::npos ? url.size() : portEnd) - hostEnd - 1);
        hostEnd = portEnd == std::string::npos ? url.size() : portEnd;
    }
    if (hostEnd < url.size()) {
        out.path = url[hostEnd] == '/' ? url.substr(hostEnd) : "/" + url.substr(hostEnd);
    }
    return true;
}

std::string sslError() {
    const unsigned long code = ERR_get_error();
    if (code == 0) return "no detail";
    char buffer[256];
    ERR_error_string_n(code, buffer, sizeof(buffer));
    return buffer;
}

/// Connect a plain TCP socket, with the timeout on the socket rather than on
/// connect() itself - the handshake and the reads that follow are where a
/// wedged host actually costs. Same shape as core/https_get.cpp.
socket_t connectTcp(const std::string& host, const std::string& port,
                    int timeoutSeconds, std::string* error) {
    net::ensureInit();

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    addrinfo* found = nullptr;
    if (getaddrinfo(host.c_str(), port.c_str(), &hints, &found) != 0 || found == nullptr) {
        *error = "cannot resolve " + host;
        return INVALID_SOCK;
    }

    socket_t sock = INVALID_SOCK;
    for (addrinfo* at = found; at != nullptr; at = at->ai_next) {
        sock = ::socket(at->ai_family, at->ai_socktype, at->ai_protocol);
        if (sock == INVALID_SOCK) continue;

#ifdef _WIN32
        const DWORD timeout = static_cast<DWORD>(timeoutSeconds) * 1000;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO,
                   reinterpret_cast<const char*>(&timeout), sizeof(timeout));
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO,
                   reinterpret_cast<const char*>(&timeout), sizeof(timeout));
#else
        timeval timeout{};
        timeout.tv_sec = timeoutSeconds;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
#endif

        if (::connect(sock, at->ai_addr, static_cast<int>(at->ai_addrlen)) == 0) break;
        net::closeSocket(sock);
        sock = INVALID_SOCK;
    }
    freeaddrinfo(found);

    if (sock == INVALID_SOCK) *error = "cannot reach " + host + ":" + port;
    return sock;
}

class Connection {
public:
    Connection() = default;
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    ~Connection() {
        if (ssl_ != nullptr) SSL_free(ssl_);
        if (ctx_ != nullptr) SSL_CTX_free(ctx_);
        if (sock_ != INVALID_SOCK) net::closeSocket(sock_);
    }

    bool open(const ParsedUrl& url, int timeoutSeconds, std::string* error) {
        sock_ = connectTcp(url.host, url.port, timeoutSeconds, error);
        if (sock_ == INVALID_SOCK) return false;
        if (!url.tls) return true;

        ctx_ = SSL_CTX_new(TLS_client_method());
        if (ctx_ == nullptr) {
            *error = "no TLS context: " + sslError();
            return false;
        }
        SSL_CTX_set_verify(ctx_, SSL_VERIFY_PEER, nullptr);
#ifdef _WIN32
        // OpenSSL's default paths are the Unix ones. On a stock Windows box
        // there is no /etc/ssl/certs, so this either failed outright or left a
        // context that trusts nothing and reported it as "certificate verify
        // failed" against a perfectly valid certificate. Windows keeps its
        // roots in a certificate store, not a file, so they are copied in
        // here. A machine that also has a bundle keeps it: both are added.
        addWindowsRootStore(ctx_);
#endif
        if (SSL_CTX_set_default_verify_paths(ctx_) != 1) {
            *error = "no trust store: " + sslError();
            return false;
        }
        SSL_CTX_set_min_proto_version(ctx_, TLS1_2_VERSION);

        ssl_ = SSL_new(ctx_);
        if (ssl_ == nullptr) {
            *error = "no TLS session: " + sslError();
            return false;
        }
        SSL_set_tlsext_host_name(ssl_, url.host.c_str());

        X509_VERIFY_PARAM* verify = SSL_get0_param(ssl_);
        std::array<unsigned char, 16> address{};
        int identity = 0;
        if (inet_pton(AF_INET, url.host.c_str(), address.data()) == 1) {
            identity = X509_VERIFY_PARAM_set1_ip(verify, address.data(), 4);
        } else if (inet_pton(AF_INET6, url.host.c_str(), address.data()) == 1) {
            identity = X509_VERIFY_PARAM_set1_ip(verify, address.data(), 16);
        } else {
            identity = X509_VERIFY_PARAM_set1_host(verify, url.host.c_str(), url.host.size());
        }
        if (identity != 1) {
            *error = "could not configure TLS peer identity: " + sslError();
            return false;
        }
        SSL_set_fd(ssl_, static_cast<int>(sock_));
        if (SSL_connect(ssl_) != 1) {
            *error = "TLS handshake failed: " + sslError();
            return false;
        }
        return true;
    }

    bool sendAll(const std::string& data, std::string* error) {
        std::size_t sent = 0;
        while (sent < data.size()) {
            const int chunk = static_cast<int>(std::min<std::size_t>(data.size() - sent, 1u << 20));
            int written;
            if (ssl_ != nullptr) {
                written = SSL_write(ssl_, data.data() + sent, chunk);
                if (written <= 0) {
                    const int reason = SSL_get_error(ssl_, written);
                    if (reason == SSL_ERROR_WANT_READ || reason == SSL_ERROR_WANT_WRITE) continue;
                    *error = "TLS write failed: " + sslError();
                    return false;
                }
            } else {
                written = static_cast<int>(net::portableSend(
                    sock_, reinterpret_cast<const uint8_t*>(data.data() + sent),
                    static_cast<std::size_t>(chunk)));
                if (written <= 0) {
                    *error = "socket write failed: " +
                             std::string(net::errorString(net::lastError()));
                    return false;
                }
            }
            sent += static_cast<std::size_t>(written);
        }
        return true;
    }

    /// > 0 bytes read, 0 at end of stream, -1 on error.
    int readSome(char* buffer, std::size_t capacity, std::string* error) {
        if (ssl_ != nullptr) {
            const int got = SSL_read(ssl_, buffer, static_cast<int>(capacity));
            if (got > 0) return got;
            const int reason = SSL_get_error(ssl_, got);
            if (reason == SSL_ERROR_ZERO_RETURN) return 0;
            if (reason == SSL_ERROR_WANT_READ || reason == SSL_ERROR_WANT_WRITE) return -1;
            if (reason == SSL_ERROR_SYSCALL && got == 0) return 0;
            *error = "TLS read failed: " + sslError();
            return -1;
        }
        const auto got = net::portableRecv(
            sock_, reinterpret_cast<uint8_t*>(buffer), capacity);
        if (got > 0) return static_cast<int>(got);
        if (got == 0) return 0;
        const int code = net::lastError();
        if (net::isConnectionClosed(code)) return 0;
        *error = "socket read failed: " + std::string(net::errorString(code));
        return -1;
    }

private:
    socket_t sock_ = INVALID_SOCK;
    SSL_CTX* ctx_ = nullptr;
    SSL* ssl_ = nullptr;
};

using Sink = std::function<bool(const char*, std::size_t)>;

std::string headerValue(const std::map<std::string, std::string>& headers,
                        const std::string& name) {
    const auto it = headers.find(name);
    return it == headers.end() ? std::string() : it->second;
}

bool resolveRedirect(const ParsedUrl& from, const std::string& location, std::string& out) {
    if (location.rfind("http://", 0) == 0 || location.rfind("https://", 0) == 0) {
        out = location;
        return true;
    }
    const std::string scheme = from.tls ? "https://" : "http://";
    if (!location.empty() && location[0] == '/') {
        out = scheme + from.host + ":" + from.port + location;
        return true;
    }
    const std::size_t slash = from.path.rfind('/');
    const std::string base = slash == std::string::npos ? "/" : from.path.substr(0, slash + 1);
    out = scheme + from.host + ":" + from.port + base + location;
    return true;
}

/// One GET, one response. The sink gets the body as it arrives, so a 200 MB
/// asset costs one buffer rather than 200 MB of heap.
HttpTransfer perform(const std::string& url, const Sink& sink,
                     int timeoutSeconds, int maxRedirects, uint64_t maxBytes,
                     const HeaderList& headers = {}, bool acceptGzip = false) {
    HttpTransfer result;
    std::string current = url;

    for (int hop = 0; hop <= maxRedirects; ++hop) {
        ParsedUrl parsed;
        if (!parseUrl(current, parsed, &result.error)) return result;

        Connection connection;
        if (!connection.open(parsed, timeoutSeconds, &result.error)) return result;

        std::string request =
            "GET " + parsed.path + " HTTP/1.1\r\n"
            "Host: " + parsed.host + "\r\n"
            "User-Agent: wowee-thin/0.1\r\n"
            "Accept: */*\r\n"
            "Accept-Encoding: " + (acceptGzip ? "gzip" : "identity") + "\r\n"
            "Connection: close\r\n";
        for (const auto& header : headers) {
            if (header.first.empty()) continue;
            request += header.first + ": " + header.second + "\r\n";
        }
        request += "\r\n";
        if (!connection.sendAll(request, &result.error)) return result;

        std::string raw;
        raw.reserve(8192);
        char buffer[16384];
        std::size_t headerEnd = std::string::npos;
        while (raw.size() < 256u * 1024u) {
            const int got = connection.readSome(buffer, sizeof(buffer), &result.error);
            if (got <= 0) {
                if (result.error.empty()) result.error = "no headers in the reply";
                return result;
            }
            raw.append(buffer, static_cast<std::size_t>(got));
            headerEnd = raw.find("\r\n\r\n");
            if (headerEnd != std::string::npos) break;
        }
        if (headerEnd == std::string::npos) {
            result.error = "headers too large";
            return result;
        }

        const std::string headerText = raw.substr(0, headerEnd);
        std::string body = raw.substr(headerEnd + 4);
        if (headerText.rfind("HTTP/", 0) != 0) {
            result.error = "not an HTTP reply";
            return result;
        }
        const std::size_t firstSpace = headerText.find(' ');
        if (firstSpace == std::string::npos) {
            result.error = "no status in the reply";
            return result;
        }
        result.status = std::atoi(headerText.c_str() + firstSpace + 1);

        std::map<std::string, std::string> headers;
        std::size_t lineStart = headerText.find("\r\n");
        while (lineStart != std::string::npos && lineStart + 2 < headerText.size()) {
            const std::size_t lineEnd = headerText.find("\r\n", lineStart + 2);
            const std::string line = headerText.substr(
                lineStart + 2,
                (lineEnd == std::string::npos ? headerText.size() : lineEnd) - lineStart - 2);
            const std::size_t colon = line.find(':');
            if (colon != std::string::npos) {
                std::string name = lower(line.substr(0, colon));
                std::string value = line.substr(colon + 1);
                while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
                    value.erase(0, 1);
                }
                while (!value.empty() && (value.back() == '\r' || value.back() == ' ')) {
                    value.pop_back();
                }
                headers[name] = value;
            }
            lineStart = lineEnd;
        }

        if (result.status == 301 || result.status == 302 || result.status == 303 ||
            result.status == 307 || result.status == 308) {
            const std::string location = headerValue(headers, "location");
            if (location.empty()) {
                result.error = "redirect without a location";
                return result;
            }
            if (!resolveRedirect(parsed, location, current)) {
                result.error = "bad redirect";
                return result;
            }
            continue;
        }

        result.etag = headerValue(headers, "etag");
        result.contentEncoding = lower(headerValue(headers, "content-encoding"));

        // A conditional GET that the bridge answered from its own cache: the
        // caller's copy is still current and no body follows.
        if (result.status == 304) {
            result.ok = true;
            result.notModified = true;
            return result;
        }

        if (result.status < 200 || result.status >= 300) {
            result.error = "HTTP " + std::to_string(result.status);
            return result;
        }

        const bool chunked = lower(headerValue(headers, "transfer-encoding")).find("chunked") !=
                             std::string::npos;
        const std::string lengthText = headerValue(headers, "content-length");
        const uint64_t declared = lengthText.empty()
            ? 0
            : std::strtoull(lengthText.c_str(), nullptr, 10);

        auto writeBody = [&](const char* data, std::size_t size) -> bool {
            if (maxBytes > 0 && result.bytes + size > maxBytes) {
                result.error = "body larger than the cap";
                return false;
            }
            if (!sink(data, size)) {
                result.error = "could not write the body";
                return false;
            }
            result.bytes += size;
            return true;
        };

        bool finished = false;
        while (!finished) {
            if (chunked) {
                // A chunk size line can straddle a read, so keep a small line
                // buffer of its own and only touch the body when it is complete.
                std::string pending = body;
                body.clear();
                std::size_t at = 0;
                bool needMore = false;
                while (!finished && !needMore) {
                    const std::size_t lineEnd = pending.find("\r\n", at);
                    if (lineEnd == std::string::npos) {
                        needMore = true;
                        break;
                    }
                    const std::string sizeText = pending.substr(at, lineEnd - at);
                    const std::size_t chunkSize =
                        std::strtoull(sizeText.c_str(), nullptr, 16);
                    at = lineEnd + 2;
                    if (chunkSize == 0) {
                        // Trailers run to the blank line; the body is done.
                        finished = true;
                        break;
                    }
                    if (pending.size() < at + chunkSize + 2) {
                        needMore = true;
                        break;
                    }
                    if (!writeBody(pending.data() + at, chunkSize)) return result;
                    at += chunkSize + 2;
                }
                body = pending.substr(std::min(at, pending.size()));
                if (!finished && needMore) {
                    const int got = connection.readSome(buffer, sizeof(buffer), &result.error);
                    if (got < 0) return result;
                    if (got == 0) {
                        result.error = "chunked body ended early";
                        return result;
                    }
                    body.append(buffer, static_cast<std::size_t>(got));
                }
            } else {
                if (!body.empty()) {
                    if (!writeBody(body.data(), body.size())) return result;
                    body.clear();
                }
                if (declared > 0 && result.bytes > declared) {
                    result.error = "body longer than content-length";
                    return result;
                }
                if (declared > 0 && result.bytes == declared) {
                    finished = true;
                    break;
                }
                const int got = connection.readSome(buffer, sizeof(buffer), &result.error);
                if (got < 0) return result;
                if (got == 0) {
                    finished = true;
                    break;
                }
                body.assign(buffer, static_cast<std::size_t>(got));
            }
        }

        if (declared > 0 && !chunked && result.bytes != declared) {
            result.error = "short body: " + std::to_string(result.bytes) + " of " +
                           std::to_string(declared);
            return result;
        }
        result.ok = true;
        return result;
    }

    result.error = "too many redirects";
    return result;
}

}  // namespace

HttpTransfer httpDownloadFile(const std::string& url, const std::string& destPath,
                              int timeoutSeconds, int maxRedirects,
                              const HeaderList& headers) {
    HttpTransfer result;
    const fs::path destination(destPath);
    const fs::path partial(destPath + ".part");

    std::error_code ec;
    fs::create_directories(destination.parent_path(), ec);

    std::ofstream out(partial, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        result.error = "cannot write " + partial.string();
        return result;
    }

    const HttpTransfer transfer = perform(
        url,
        [&out](const char* data, std::size_t size) {
            out.write(data, static_cast<std::streamsize>(size));
            return out.good();
        },
        timeoutSeconds, maxRedirects, 0, headers);
    out.flush();
    const bool wrote = out.good();
    out.close();

    if (!transfer.ok || !wrote) {
        fs::remove(partial, ec);
        result = transfer;
        if (result.error.empty()) result.error = "could not write " + partial.string();
        return result;
    }

    fs::remove(destination, ec);
    fs::rename(partial, destination, ec);
    if (ec) {
        fs::remove(partial, ec);
        result.error = "could not move the download into place: " + ec.message();
        return result;
    }
    return transfer;
}

HttpTransfer httpGetText(const std::string& url, std::string& out,
                         std::size_t maxBytes, int timeoutSeconds, int maxRedirects,
                         const HeaderList& headers) {
    out.clear();
    const HttpTransfer transfer = perform(
        url,
        [&out](const char* data, std::size_t size) {
            out.append(data, size);
            return true;
        },
        timeoutSeconds, maxRedirects, maxBytes, headers, /*acceptGzip=*/true);
    if (!transfer.ok) {
        out.clear();
        return transfer;
    }
    if (transfer.contentEncoding.find("gzip") == std::string::npos) return transfer;

    // 19 MB of manifest arrives as 2.3 MB. Inflate into a second buffer at
    // once; zlib cannot be told a maximum up front, so grow in one chunk steps
    // and stop at maxBytes like the transfer above does.
    std::string plain;
    plain.reserve(out.size() * 8);
    z_stream stream{};
    if (inflateInit2(&stream, 15 + 32) != Z_OK) {  // +32: zlib and gzip headers
        out.clear();
        HttpTransfer failed = transfer;
        failed.ok = false;
        failed.error = "could not start the gzip decoder";
        return failed;
    }
    stream.next_in = reinterpret_cast<Bytef*>(out.data());
    stream.avail_in = static_cast<uInt>(out.size());
    std::array<char, 65536> buffer{};
    int status = Z_OK;
    while (status == Z_OK) {
        stream.next_out = reinterpret_cast<Bytef*>(buffer.data());
        stream.avail_out = static_cast<uInt>(buffer.size());
        status = inflate(&stream, Z_NO_FLUSH);
        const std::size_t produced = buffer.size() - stream.avail_out;
        if (produced > 0) {
            if (maxBytes > 0 && plain.size() + produced > maxBytes) {
                inflateEnd(&stream);
                out.clear();
                HttpTransfer failed = transfer;
                failed.ok = false;
                failed.error = "decompressed body larger than the cap";
                return failed;
            }
            plain.append(buffer.data(), produced);
        }
        if (stream.avail_in == 0 && status == Z_OK && produced == 0) break;
    }
    inflateEnd(&stream);
    if (status != Z_STREAM_END) {
        out.clear();
        HttpTransfer failed = transfer;
        failed.ok = false;
        failed.error = "gzip body ended early";
        return failed;
    }
    out = std::move(plain);
    return transfer;
}

}  // namespace wowee::core

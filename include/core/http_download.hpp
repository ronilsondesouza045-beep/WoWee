#pragma once

/// A blocking HTTP/1.1 GET that can write a body straight to disk.
///
/// The client already links OpenSSL for the auth path and SDL_net is not in
/// the tree, so this is the same socket + TLS shape as core/https_get.cpp with
/// three things that one deliberately leaves out: plain http:// (a bridge on
/// the LAN or a tunnel in front of it), streaming a body larger than memory
/// (one asset, not one release document), and caller-supplied headers (the
/// asset bridge wants a bearer token and an If-None-Match).
///
/// Call it off the render thread. It blocks on DNS, connect, handshake, and
/// every read.

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace wowee::core {

using HeaderList = std::vector<std::pair<std::string, std::string>>;

struct HttpTransfer {
    /// False when the exchange never completed - DNS, connect, TLS, a read, or
    /// the write to disk. `status` may still be set when the server answered
    /// and the answer was an error.
    bool ok = false;
    /// True when the server answered 304 to an If-None-Match. `ok` is true and
    /// `bytes` is zero; the caller already has the body.
    bool notModified = false;
    int status = 0;
    uint64_t bytes = 0;
    std::string etag;
    /// `Content-Encoding` as the server spelled it, lowercased. Empty for a
    /// plain body. Only httpGetText asks for a compressed one.
    std::string contentEncoding;
    std::string error;
};

/// GET `url` into `destPath` atomically: the bytes land in `<destPath>.part`
/// and are renamed only once the whole body arrived, so a torn download is
/// never mistaken for an asset.
///
/// Redirects are followed up to `maxRedirects`. `timeoutSeconds` covers each
/// socket operation, not the whole transfer: a large asset on a slow link is
/// still one asset, and a dead peer is still a timeout.
HttpTransfer httpDownloadFile(const std::string& url, const std::string& destPath,
                              int timeoutSeconds = 60, int maxRedirects = 5,
                              const HeaderList& headers = {});

/// GET `url` into memory, for small documents (the asset manifest). `maxBytes`
/// caps the body so a hostile endpoint cannot exhaust memory.
///
/// Asks for gzip and inflates it. The manifest is 19 MB of JSON and 2.3 MB
/// compressed, which on a phone is the difference between a cold start and a
/// progress bar. A server that ignores the header answers plain, and that path
/// is unchanged.
HttpTransfer httpGetText(const std::string& url, std::string& out,
                         std::size_t maxBytes = 64u * 1024u * 1024u,
                         int timeoutSeconds = 60, int maxRedirects = 5,
                         const HeaderList& headers = {});

}  // namespace wowee::core

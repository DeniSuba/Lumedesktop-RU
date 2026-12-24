#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include "platform/windows/wallpaper/download.h"
#include "apps/shell/wallpaper_session.h"
#include "vendor/nlohmann/json.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <future>
#include <mutex>
#include <iostream>
#include <thread>
#include <vector>

namespace {
using namespace std::chrono_literals;
using namespace lume::platform::windows::wallpaper;
using lume::wallpaper::CatalogItem;
void Expect(bool value, const char* reason) {
    if (!value) { std::cerr << "FAIL: " << reason << '\n'; std::exit(1); }
}
class Server {
public:
    explicit Server(std::vector<std::string> replies, int delayMs = 0) {
        listener_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in address{}; address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        Expect(listener_ != INVALID_SOCKET &&
            bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 &&
            listen(listener_, 5) == 0, "create isolated HTTP fixture");
        int length = sizeof(address);
        getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &length);
        port_ = ntohs(address.sin_port);
        worker_ = std::thread([this, replies = std::move(replies), delayMs] {
            for (const auto& reply : replies) {
                auto client = accept(listener_, nullptr, nullptr);
                if (client == INVALID_SOCKET) break;
                char bytes[4096];
                DWORD timeout = 3000;
                setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
                const auto got = recv(client, bytes, sizeof(bytes), 0);
                { std::lock_guard<std::mutex> lock(mutex_); headers_.emplace_back(bytes, got > 0 ? static_cast<std::size_t>(got) : 0); }
                ++requests;
                for (int elapsed = 0; elapsed < delayMs && !stopped_; elapsed += 10)
                    std::this_thread::sleep_for(10ms);
                std::size_t sent = 0;
                while (sent < reply.size() && !stopped_) {
                    const auto count = send(client, reply.data() + sent,
                        static_cast<int>(std::min<std::size_t>(16384, reply.size() - sent)), 0);
                    if (count <= 0) break;
                    sent += static_cast<std::size_t>(count);
                }
                shutdown(client, SD_BOTH); closesocket(client);
                if (stopped_) break;
            }
        });
    }
    ~Server() { stopped_ = true; closesocket(listener_); if (worker_.joinable()) worker_.join(); }
    std::string Url() const { return "http://127.0.0.1:" + std::to_string(port_) + "/lume/test.mp4"; }
    std::atomic<unsigned> requests{0};
    std::vector<std::string> Headers() { std::lock_guard<std::mutex> lock(mutex_); return headers_; }
private:
    std::mutex mutex_;
    std::vector<std::string> headers_;
    SOCKET listener_ = INVALID_SOCKET;
    unsigned short port_ = 0;
    std::atomic<bool> stopped_{false};
    std::thread worker_;
};
std::string Response(const std::string& body, int status = 200, std::string type = "video/mp4") {
    return "HTTP/1.1 " + std::to_string(status) + " Fixture\r\nContent-Type: " + type +
        "\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
}
// This deliberately simple test writer verifies the download/encryption boundary.
// Production must provide authenticated encryption; this fixture is never linked.
class FixtureWriter final : public IProtectedDownloadWriter {
public:
    explicit FixtureWriter(const std::string& path) : file_(std::filesystem::u8path(path), std::ios::binary) {
        file_ << "LUMEWP02";
    }
    bool Append(const std::uint8_t* bytes, std::size_t size, std::string&) noexcept override {
        maxChunk = std::max(maxChunk, size);
        for (std::size_t i = 0; i < size; ++i) file_.put(static_cast<char>(bytes[i] ^ 0x5a));
        return static_cast<bool>(file_);
    }
    bool Finish(std::string&) noexcept override { file_.flush(); const auto ok = bool(file_); file_.close(); return ok; }
    static std::size_t maxChunk;
private:
    std::ofstream file_;
};
std::size_t FixtureWriter::maxChunk = 0;
DownloadOptions Options() {
    DownloadOptions result;
    result.allowLoopbackForTests = true;
    result.protectedWriter = [](const std::string& path, std::string&) {
        return std::make_unique<FixtureWriter>(path);
    };
    return result;
}
CatalogItem Item(const std::string& url) {
    CatalogItem item;
    item.id = "fixture"; item.title = "Fixture";
    item.kind = lume::wallpaper::MediaKind::Video;
    item.mediaUrl = url; item.sizeBytes = 3;
    item.sha256 = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
    return item;
}
void SuccessAndRetry(const std::filesystem::path& base) {
    Server server({Response({}, 503), Response("abc")});
    std::atomic<bool> cancel{false};
    unsigned progress = 0;
    const auto destination = (base / "success.apk").u8string();
    const auto result = Download(Item(server.Url()), destination, cancel,
        [&progress](const DownloadProgress& value) { ++progress; Expect(value.receivedBytes <= 3, "bounded progress"); },
        Options());
    Expect(result.ok && result.receivedBytes == 3 && server.requests == 2, "retry then publish verified encrypted media");
    Expect(progress > 0 && FixtureWriter::maxChunk <= 64 * 1024, "stream bounded chunks into protected writer");
    std::ifstream input(std::filesystem::u8path(destination), std::ios::binary);
    const std::string encoded{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    Expect(encoded == std::string("LUMEWP02") + ";89", "download never writes plaintext around protected writer");
}
// A CDN slice that ends a response early: keep the good bytes and continue
// with a Range from where it stopped, including past an empty 206.
void ResumeShortBody(const std::filesystem::path& base) {
    const std::string head = "HTTP/1.1 206 Fixture\r\nContent-Type: video/mp4\r\nContent-Range: bytes 1-2/3\r\n"
        "Content-Length: 2\r\nConnection: close\r\n\r\n";
    Server server({"HTTP/1.1 200 Fixture\r\nContent-Type: video/mp4\r\nContent-Length: 3\r\nConnection: close\r\n\r\na",
        head, head + "bc"});
    std::atomic<bool> cancel{false};
    const auto destination = (base / "resumed.apk").u8string();
    const auto result = Download(Item(server.Url()), destination, cancel, {}, Options());
    Expect(result.ok && result.receivedBytes == 3 && server.requests == 3, "short bodies resume instead of restarting");
    const auto headers = server.Headers();
    Expect(headers.size() == 3 && headers[0].find("Range:") == std::string::npos &&
        headers[1].find("Range: bytes=1-2") != std::string::npos && headers[2].find("Range: bytes=1-2") != std::string::npos,
        "resume asks only for the missing bytes");
    std::ifstream input(std::filesystem::u8path(destination), std::ios::binary);
    const std::string encoded{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    Expect(encoded == std::string("LUMEWP02") + ";89", "resumed bytes form the verified file once");
}
void FailureDoesNotPublish(const std::filesystem::path& base) {
    Server server({Response("abd")});
    const auto target = base / "unchanged.apk";
    { std::ofstream output(target, std::ios::binary); output << "prior"; }
    std::atomic<bool> cancel{false};
    const auto result = Download(Item(server.Url()), target.u8string(), cancel, {}, Options());
    Expect(!result.ok && result.error == "WALLPAPER_SHA256_MISMATCH", "SHA256 mismatch is terminal");
    std::ifstream input(target, std::ios::binary);
    const std::string previous{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    Expect(previous == "prior", "failed verification preserves previous completed file");
    for (const auto& file : std::filesystem::directory_iterator(base))
        Expect(file.path().extension() != ".download", "failed transfer removes only its temporary file");
}
void Cancellation(const std::filesystem::path& base) {
    Server server({Response("abc")}, 4000);
    std::atomic<bool> cancel{false};
    const auto start = std::chrono::steady_clock::now();
    auto job = std::async(std::launch::async, [&] {
        return Download(Item(server.Url()), (base / "cancel.apk").u8string(), cancel, {}, Options());
    });
    while (!server.requests && std::chrono::steady_clock::now() - start < 2s)
        std::this_thread::sleep_for(5ms);
    Expect(server.requests == 1, "request actually entered a waiting network operation");
    const auto cancelledAt = std::chrono::steady_clock::now();
    cancel = true;
    Expect(job.wait_for(1s) == std::future_status::ready, "cancellation aborts waiting network handle promptly");
    const auto result = job.get();
    Expect(result.cancelled && !result.ok && std::chrono::steady_clock::now() - cancelledAt < 1s,
        "cancellation has a distinct terminal result");
    Expect(!std::filesystem::exists(base / "cancel.apk"), "cancelled transfer does not publish");
}
void CancelWithExclusiveWriter(const std::filesystem::path& base) {
    const auto root=base/"cancel-exclusive";
    const auto target=root/"unchanged.apk";
    std::filesystem::create_directories(root);
    {std::ofstream prior(target,std::ios::binary);prior<<"previous";}
    std::atomic<bool> cancel{false};
    auto factory=MakeProtectedWriterFactory(root.u8string());
    DownloadOptions options;
    options.protectedWriter=[&](const std::string& path,std::string& error){
        auto writer=factory(path,error);
        Expect(bool(writer),"native exclusive writer created before cancellation");
        cancel=true;
        return writer;
    };
    const auto result=Download(Item("https://static.lumedesktop.com/lume/test.mp4"),target.u8string(),cancel,{},options);
    Expect(result.cancelled&&!result.ok,"cancellation between writer creation and transfer is reported");
    for(const auto& file:std::filesystem::directory_iterator(root))
        Expect(file.path().extension()!=".download","exclusive writer closes before staging cleanup on early cancellation");
    std::ifstream input(target,std::ios::binary);
    Expect(std::string(std::istreambuf_iterator<char>(input),{})=="previous","early cancellation preserves completed wallpaper");
}
void ProtectionAndOrigin(const std::filesystem::path& base) {
    std::atomic<bool> cancel{false};
    auto item = Item("https://static.lumedesktop.com/lume/test.mp4");
    Expect(Download(item, (base / "never.apk").u8string(), cancel).error ==
        "WALLPAPER_PROTECTION_UNAVAILABLE", "production refuses plaintext fallback");
    item.mediaUrl = "https://static.lumedesktop.com.evil.invalid/lume/test.mp4";
    Expect(Download(item, (base / "never.apk").u8string(), cancel, {}, Options()).error ==
        "WALLPAPER_DOWNLOAD_URL_INVALID", "download independently validates catalog origin");
    item.mediaUrl = "http://127.0.0.1:9/lume/test.mp4";
    auto options = Options(); options.allowLoopbackForTests = false;
    Expect(Download(item, (base / "never.apk").u8string(), cancel, {}, options).error ==
        "WALLPAPER_DOWNLOAD_URL_INVALID", "production never enables fixture HTTP");
}
void HttpValidation(const std::filesystem::path& base) {
    std::atomic<bool> cancel{false};
    {
        Server server({"HTTP/1.1 200 Fixture\r\nContent-Type: video/mp4\r\nContent-Encoding: gzip\r\n"
            "Content-Length: 3\r\nConnection: close\r\n\r\nabc"});
        auto result = Download(Item(server.Url()), (base / "gzip.apk").u8string(), cancel, {}, Options());
        Expect(!result.ok && result.error == "WALLPAPER_CONTENT_ENCODING", "wallpaper media still refuses encoded bodies");
    }
    {
        Server server({Response("abc", 200, "text/html")});
        auto result = Download(Item(server.Url()), (base / "html.apk").u8string(), cancel, {}, Options());
        Expect(!result.ok && result.error == "WALLPAPER_CONTENT_TYPE_INVALID",
            "reject HTML disguised as media before encrypted publication");
    }
    {
        Server server({Response("abcd")});
        auto result = Download(Item(server.Url()), (base / "size.apk").u8string(), cancel, {}, Options());
        Expect(!result.ok && result.error == "WALLPAPER_SIZE_MISMATCH", "declared size must match signed catalog metadata");
    }
    {
        Server server({"HTTP/1.1 302 Found\r\nLocation: https://evil.invalid/steal.mp4\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"});
        auto result = Download(Item(server.Url()), (base / "redirect.apk").u8string(), cancel, {}, Options());
        Expect(!result.ok && result.error == "WALLPAPER_HTTP_REDIRECT", "every redirect is independently allowlisted");
    }
}
void NativeEncryptedRanges(const std::filesystem::path& base) {
    const auto readOnlyRoot = base / "reader-only";
    std::string readOnlyError;
    Expect(!EncryptedMediaReader::Open(readOnlyRoot.u8string(),
        (readOnlyRoot / "media" / "missing.apk").u8string(), readOnlyError) &&
        !std::filesystem::exists(readOnlyRoot / "cache-key.bin"),
        "opening media never provisions or replaces a library encryption key");
    const auto root = base / "native";
    const auto path = root / "media" / "native.apk";
    std::filesystem::create_directories(path.parent_path());
    std::string error;
    auto factory = MakeProtectedWriterFactory(root.u8string());
    auto writer = factory(path.u8string(), error);
    Expect(bool(writer), "create DPAPI-backed native AES writer");
    std::string plain(140000, 'a');
    for (std::size_t i = 0; i < plain.size(); ++i) plain[i] = static_cast<char>(i % 251);
    Expect(writer->Append(reinterpret_cast<const std::uint8_t*>(plain.data()), 37000, error) &&
        writer->Append(reinterpret_cast<const std::uint8_t*>(plain.data() + 37000), plain.size() - 37000, error) &&
        writer->Finish(error), "encrypt multiple authenticated records without plaintext staging");
    writer.reset();
    auto reader = EncryptedMediaReader::Open(root.u8string(), path.u8string(), error);
    Expect(reader && reader->Size() == plain.size(), "native header authenticates media size");
    std::string range(80000, '\0'); std::size_t read = 0;
    Expect(reader->Read(65000, range.data(), range.size(), read) && read == plain.size() - 65000 &&
        range.substr(0, read) == plain.substr(65000), "decrypt authenticated range across record boundaries");
    Expect(reader->Read(plain.size(), range.data(), range.size(), read) && read == 0,
        "EOF read returns zero bytes");
    reader.reset();
    {
        std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
        file.seekg(80 + 40); char byte = 0; file.read(&byte, 1); byte ^= 1;
        file.seekp(80 + 40); file.write(&byte, 1);
    }
    reader = EncryptedMediaReader::Open(root.u8string(), path.u8string(), error);
    Expect(reader && !reader->Read(0, range.data(), 8, read) && read == 0,
        "GCM tampering fails before unauthenticated bytes reach caller");
    reader.reset();
    std::filesystem::remove(root / "cache-key.bin");
    Expect(!EncryptedMediaReader::Open(root.u8string(), path.u8string(), error),
        "lost DPAPI key never silently replaces existing encrypted library key");
}
std::string Manifest(bool video) {
    using Json = nlohmann::json;
    return Json{{"wallpapers", Json::array({{
        {"id", video ? "video" : "image"}, {"title", "Fixture"},
        {"sizeBytes", 3}, {"sha256", Item({}).sha256},
        {"downloadUrl", video ? "https://static.lumedesktop.com/lume/video.mp4" :
            "https://static.lumedesktop.com/lume/image.jpg"}
    }})}}.dump();
}
void PartialCatalogs() {
    {
        std::atomic<bool> cancel{false};
        Server videos({Response(Manifest(true), 200, "application/json")});
        Server images({Response(Manifest(false), 200, "application/json")});
        unsigned ready=0;
        const auto result=FetchCatalog(cancel,{videos.Url(),images.Url(),true},[&](const auto& partial) {
            ++ready;
            Expect(partial.error.empty() && partial.videoCatalogLoaded && !partial.imageCatalogLoaded &&
                partial.items.size()==1 && images.requests==0,
                "validated videos become available before the image catalog request starts");
        });
        Expect(ready==1 && result.error.empty() && result.videoCatalogLoaded && result.imageCatalogLoaded &&
            result.items.size()==2,"early video delivery preserves the final combined catalog");
    }
    {
        std::atomic<bool> cancel{false};
        Server videos({Response(Manifest(true), 200, "application/json")});
        Server images({Response(Manifest(false), 200, "application/json")});
        CatalogFetchOptions options{videos.Url(), images.Url(), true, true};
        const auto result = FetchCatalog(cancel, options);
        Expect(result.error.empty() && result.videoCatalogLoaded && !result.imageCatalogLoaded &&
            result.items.size() == 1 && videos.requests == 1 && images.requests == 0,
            "preview metadata refresh fetches only videos and leaves the image collection untouched");
    }
    std::atomic<bool> cancel{false};
    {
        // {"wallpapers":[]} gzip encoded, as a compressing CDN returns it.
        const unsigned char gzip[] = {0x1f,0x8b,0x08,0x00,0x00,0x00,0x00,0x00,0x02,0x0a,0xab,0x56,0x2a,0x4f,0xcc,0xc9,
            0x29,0x48,0x2c,0x48,0x2d,0x2a,0x56,0xb2,0x8a,0x8e,0xad,0x05,0x00,0xbd,0xe9,0xe1,0x86,0x11,0x00,0x00,0x00};
        const std::string body(reinterpret_cast<const char*>(gzip), sizeof(gzip));
        Server videos({Response(Manifest(true), 200, "application/json")});
        Server images({"HTTP/1.1 200 Fixture\r\nContent-Type: application/json\r\nContent-Encoding: gzip\r\nContent-Length: " +
            std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body});
        const auto result = FetchCatalog(cancel, {videos.Url(), images.Url(), true});
        Expect(result.error.empty() && result.videoCatalogLoaded && result.imageCatalogLoaded && result.items.size() == 1,
            "a gzip encoded manifest is decoded and loads");
    }
    {
        Server videos({Response(Manifest(true), 200, "application/json")});
        Server images({Response("{", 200, "application/json")});
        CatalogFetchOptions options{videos.Url(), images.Url(), true};
        const auto result = FetchCatalog(cancel, options);
        Expect(result.items.size() == 1 && result.videoCatalogLoaded && !result.imageCatalogLoaded &&
            result.error.find("image:") == 0, "partial catalog success reports exactly the valid collection");
    }
    {
        Server videos({Response("{}", 200, "application/json")});
        Server images({Response("{\"wallpapers\":[]}", 200, "application/json")});
        CatalogFetchOptions options{videos.Url(), images.Url(), true};
        const auto result = FetchCatalog(cancel, options);
        Expect(result.items.empty() && !result.videoCatalogLoaded && result.imageCatalogLoaded,
            "valid empty catalog is distinguishable from a failed fetch");
    }
    {
        Server videos({Response(Manifest(false), 200, "application/json")});
        Server images({Response(Manifest(false), 200, "application/json")});
        CatalogFetchOptions options{videos.Url(), images.Url(), true};
        const auto result = FetchCatalog(cancel, options);
        Expect(!result.videoCatalogLoaded && result.imageCatalogLoaded && result.items.size() == 1,
            "wrong media kind cannot contaminate the independently refreshed collection");
    }
}
void CustomSourceTransfers(const std::filesystem::path& base) {
    using Json = nlohmann::json;
    const std::string source = "https://wallpapers.example.org/catalog.json";
    // Synthetic one-pixel PNG, generated from RGB bytes (24,68,127).
    const unsigned char png[] = {0x89,0x50,0x4e,0x47,0x0d,0x0a,0x1a,0x0a,0x00,0x00,0x00,0x0d,0x49,0x48,0x44,0x52,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x01,0x08,0x02,0x00,0x00,0x00,0x90,0x77,0x53,0xde,0x00,0x00,0x00,0x0c,0x49,0x44,0x41,0x54,0x78,0x9c,0x63,0x90,0x70,0xa9,0x07,0x00,0x01,0x53,0x00,0xdc,0x71,0xf7,0xd1,0x3d,0x00,0x00,0x00,0x00,0x49,0x45,0x4e,0x44,0xae,0x42,0x60,0x82};
    const std::string bytes(reinterpret_cast<const char*>(png), sizeof(png));
    const Json record{{"id", "fixture"}, {"title", "Fixture"}, {"author", "Synthetic test"}, {"license", "CC0-1.0"},
        {"mediaUrl", "https://wallpapers.example.org/media/fixture.png"}, {"width", 1}, {"height", 1},
        {"sizeBytes", bytes.size()}, {"sha256", "9cf156c68f32bedf9d2011556acae5a0d0208405d24cd5e28371f9fbf42b6641"}};
    const auto manifest = Json{{"version", 1}, {"wallpapers", Json::array({record})}}.dump();
    const auto scratch = base / "custom-source-private";
    std::filesystem::create_directory(scratch);
    std::atomic<bool> cancel{false};
    Server catalog({Response(manifest, 200, "application/json")});
    const auto loaded = FetchCustomCatalog(source, cancel, catalog.Url());
    Expect(loaded.error.empty() && loaded.items.size() == 1 && catalog.requests == 1,
        "custom HTTP fixture is validated using declared HTTPS source origin");
    const auto entry = loaded.items.front();
    {
        Server auth({"HTTP/1.1 401 Fixture\r\nWWW-Authenticate: NTLM\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"});
        const auto result = FetchCustomCatalog(source, cancel, auth.Url());
        Expect(!result.error.empty() && auth.requests == 1, "custom catalogue does not negotiate server credentials");
    }
    {
        Server media({Response(bytes, 200, "image/png")});
        const auto result = DownloadCustomMedia(source, entry, scratch.u8string(), cancel, media.Url());
        Expect(result.ok && result.receivedBytes == sizeof(png) && media.requests == 1,
            "verified custom PNG written as a new private local resource");
        const auto path = std::filesystem::u8path(result.path);
        std::ifstream file(path, std::ios::binary);
        const std::string actual{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
        Expect(path.parent_path() == scratch && path.extension() == ".png" && actual == bytes, "exact custom media bytes, not official encrypted format");
        file.close(); std::filesystem::remove(path);
    }
    {
        Server target({Response(bytes, 200, "image/png")});
        Server redirect({"HTTP/1.1 302 Fixture\r\nLocation: " + target.Url() + "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"});
        const auto result = DownloadCustomMedia(source, entry, scratch.u8string(), cancel, redirect.Url());
        Expect(!result.ok && result.error == "WALLPAPER_HTTP_REDIRECT" && redirect.requests == 1 && target.requests == 0,
            "custom media redirect is never followed");
    }
    {
        Server badMime({Response(bytes, 200, "text/html")});
        Expect(DownloadCustomMedia(source, entry, scratch.u8string(), cancel, badMime.Url()).error ==
            "WALLPAPER_CONTENT_TYPE_INVALID", "reject mistaken content MIME type");
    }
    {
        auto invalid = entry; invalid.media.sha256 = std::string(64, 'a');
        Server badHash({Response(bytes, 200, "image/png")});
        Expect(DownloadCustomMedia(source, invalid, scratch.u8string(), cancel, badHash.Url()).error ==
            "WALLPAPER_SHA256_MISMATCH", "custom media digest checked before publishing path");
    }
    {
        auto disguised = entry; disguised.media.sizeBytes = 3; disguised.media.sha256 = Item({}).sha256;
        Server script({Response("abc", 200, "image/png")});
        Expect(DownloadCustomMedia(source, disguised, scratch.u8string(), cancel, script.Url()).error ==
            "CUSTOM_DOWNLOAD_FORMAT", "matching digest cannot admit a mislabeled script as image");
    }
    {
        auto wrong = entry; wrong.media.mediaUrl = "https://other.example.org/media/fixture.png";
        Server unused({Response(bytes, 200, "image/png")});
        Expect(!DownloadCustomMedia(source, wrong, scratch.u8string(), cancel, unused.Url()).ok && unused.requests == 0,
            "catalog cannot route custom import to a different origin");
    }
    {
        Server target({Response(manifest, 200, "application/json")});
        Server redirect({"HTTP/1.1 302 Fixture\r\nLocation: " + target.Url() + "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"});
        Expect(FetchCustomCatalog(source, cancel, redirect.Url()).error == "WALLPAPER_HTTP_REDIRECT" && target.requests == 0,
            "custom catalogue redirect also rejected");
    }
    Expect(std::filesystem::is_empty(scratch), "all unsuccessful custom transfers leave no temporary files");
    // Exercise the real owning actor, WinHTTP transport, verified staging and
    // persistent library together. Only the test HTTPS->loopback mapping differs.
    {
        namespace fs = std::filesystem;
        using Session = lume::shell::WallpaperSession;
        using Action = lume::ui::WallpaperAction;
        using Command = lume::ui::WallpaperPageCommand;
        const auto root=base/"custom-actor";
        fs::create_directories(root);
        Server manifestServer({Response(manifest,200,"application/json")});
        auto corrupted=bytes;corrupted.back()^=1;
        Server mediaServer({Response(corrupted,200,"image/png"),Response(bytes,200,"image/png")});
        lume::shell::WallpaperSessionOptions options;
        options.root=root.u8string();options.executable=(root/"not-a-player.exe").wstring();options.verification=true;
        options.verificationCustomFixtureUrl=[&](std::string_view url) {
            if(url==source)return manifestServer.Url();
            if(url=="https://wallpapers.example.org/media/fixture.png")return mediaServer.Url();
            return std::string{};
        };
        const auto state=[](const Session& session) {
            const auto snapshot=session.State();
            return snapshot.empty()?Json::object():Json::parse(snapshot.begin(),snapshot.end());
        };
        const auto wait=[](const std::function<bool()>& condition) {
            const auto deadline=GetTickCount64()+5000;
            do {
                MSG message{};
                while(PeekMessageW(&message,nullptr,0,0,PM_REMOVE)) {
                    TranslateMessage(&message);DispatchMessageW(&message);
                }
                if(condition())return true;
                Sleep(5);
            }while(GetTickCount64()<deadline);
            return false;
        };
        Session session(GetModuleHandleW(nullptr),options,[](const auto&){});
        Expect(session.Restore()&&wait([&]{return !session.State().empty()&&!session.HasWork();}),"initialize isolated custom actor");
        const auto send=[&](const Command& command) {
            const auto revision=state(session).value("revision",std::uint64_t{0});
            session.HandlePage(command);
            Expect(wait([&]{return state(session).value("revision",std::uint64_t{0})>revision&&!session.HasWork();}),
                "custom transfer reaches terminal actor snapshot");
            return state(session);
        };
        Command command;command.action=Action::SourceAdd;command.sourceName="Fixture";command.sourceUrl=source;
        const auto added=send(command);
        Expect(added["customSources"].size()==1,"save synthetic HTTPS source");
        command={};command.id=added["customSources"][0]["id"].get<std::string>();command.action=Action::SourceRefresh;
        const auto actorCatalog=send(command);
        Expect(actorCatalog["customCatalog"]["status"]=="ready"&&actorCatalog["customCatalog"]["items"].size()==1&&
            !actorCatalog["customCatalog"]["items"][0].contains("mediaUrl")&&manifestServer.requests==1,
            "refresh through actor; no raw media URL in WebView snapshot");
        command.action=Action::SourceImport;command.itemId="unlisted";
        Expect(send(command)["error"]=="CUSTOM_CATALOG_NOT_FOUND"&&mediaServer.requests==0,
            "actor rejects unlisted item before network request");
        command.itemId="fixture";
        auto rejected=send(command);
        Expect(rejected["error"]=="WALLPAPER_SHA256_MISMATCH"&&rejected["library"].empty()&&mediaServer.requests==1,
            "corrupt download cannot reach persistent library");
        const auto imported=send(command);
        Expect(imported["error"]==""&&imported["library"].size()==1&&mediaServer.requests==2&&
            imported["library"][0]["official"]==false&&imported["library"][0]["author"]=="Synthetic test"&&
            imported["library"][0]["license"]=="CC0-1.0"&&imported["library"][0]["width"]==1,
            "verified download reaches local library and attribution snapshot");
        const auto localId=imported["library"][0]["id"].get<std::string>();
        Expect(!session.IsOfficialId(localId),"custom import cannot be classified as official");
        for(const auto& stagingEntry:fs::directory_iterator(root))
            Expect(stagingEntry.path().filename().u8string().rfind("custom-source-",0)!=0,"verified staging removed after transfer");
        command.action=Action::SourceRemove;command.itemId.clear();
        Expect(send(command)["customSources"].empty()&&state(session)["library"].size()==1,"source removal preserves downloaded media");
        session.Shutdown();
        Session reopened(GetModuleHandleW(nullptr),options,[](const auto&){});
        Expect(reopened.Restore()&&wait([&]{return !reopened.State().empty()&&!reopened.HasWork();}),"reload custom library");
        const auto persisted=state(reopened);
        Expect(persisted["customSources"].empty()&&persisted["library"].size()==1&&
            persisted["library"][0]["id"]==localId&&persisted["library"][0]["license"]=="CC0-1.0",
            "local identity and attribution survive restart and source removal");
        reopened.Shutdown();
    }
}
void OfficialCatalogPresentation() {
    using Json = nlohmann::json;
    auto manifest = Json::parse(Manifest(true));
    const auto fixture = manifest["wallpapers"][0];
    manifest["wallpapers"] = Json::array();
    for (const auto* id : {"forest-2", "eb-sunflower-girl", "media-player", "wlop-2-2",
             "hatsune-miku-night-beach", "3d-snowflakes", "wlop-2",
             "hatsune-miku-nostalgic-night"}) {
        auto record = fixture;
        record["id"] = id;
        manifest["wallpapers"].push_back(record);
    }
    manifest["wallpapers"][0]["title"] = "Forest 2";
    manifest["wallpapers"][1]["displayName"] = u8"EB\u5341 Sunflower Girl";
    std::atomic<bool> cancel{false};
    for (const auto* imagesBody : {"{\"wallpapers\":[]}", "{"}) {
        Server videos({Response(manifest.dump(), 200, "application/json")});
        Server images({Response(imagesBody, 200, "application/json")});
        const auto result = FetchCatalog(cancel, {videos.Url(), images.Url(), true});
        Expect(result.videoCatalogLoaded && result.items.size() == 4 &&
            result.items[0].id == "forest-2" && result.items[0].title == "Forest" &&
            result.items[1].id == "eb-sunflower-girl" && result.items[1].title == "Sunflower Girl" &&
            result.items[2].id == "wlop-2" && result.items[3].id == "hatsune-miku-nostalgic-night",
            "full and partial online refreshes apply the same exact official listing policy");
    }
    manifest["wallpapers"][2]["downloadUrl"] = "https://static.lumedesktop.com/lume/hidden.jpg";
    Server videos({Response(manifest.dump(), 200, "application/json")});
    Server images({Response("{\"wallpapers\":[]}", 200, "application/json")});
    const auto invalid = FetchCatalog(cancel, {videos.Url(), images.Url(), true});
    Expect(!invalid.videoCatalogLoaded && invalid.imageCatalogLoaded && invalid.items.empty() &&
        invalid.error == "video:WALLPAPER_CATALOG_COLLECTION",
        "hidden online items cannot bypass collection validation");
}
}
// Explicit network diagnostic only: downloads one real official wallpaper
// (multi-connection for large files) into a temporary library, verifies its
// SHA-256 and reports the speed. Usage: --live <url> <sha256> <bytes>
int Live(int argc, char** argv) {
    if (argc != 5) { std::cerr << "usage: --live <url> <sha256> <bytes>\n"; return 2; }
    lume::wallpaper::CatalogItem item;
    item.id = "live-download-probe";
    item.mediaUrl = argv[2];
    item.sha256 = argv[3];
    item.sizeBytes = std::stoull(argv[4]);
    item.kind = lume::wallpaper::MediaKind::Video;
    const auto root = std::filesystem::temp_directory_path() /
        ("lume-live-download-" + std::to_string(GetCurrentProcessId()));
    std::filesystem::create_directories(root);
    std::atomic<bool> cancel{false};
    DownloadOptions options;
    options.protectedWriter = MakeProtectedWriterFactory(root.u8string());
    const auto start = std::chrono::steady_clock::now();
    const auto result = Download(item, (root / "probe.apk").u8string(), cancel, {}, options);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    std::cout << "ok=" << result.ok << " error=" << result.error << " bytes=" << result.receivedBytes
              << " seconds=" << seconds << " speed=" << (result.receivedBytes / seconds / 1024 / 1024) << " MB/s\n";
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
    return result.ok ? 0 : 1;
}
int main(int argc, char** argv) {
    if (argc >= 2 && std::string(argv[1]) == "--live") return Live(argc, argv);
    WSADATA data{}; Expect(WSAStartup(MAKEWORD(2, 2), &data) == 0, "Winsock fixture start");
    const auto fixtureRoot = std::filesystem::absolute(std::filesystem::current_path() / "build-artifacts" / "fixtures");
    const auto base = fixtureRoot /
        ("lume-wallpaper-download-test-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(base);
    SuccessAndRetry(base);
    ResumeShortBody(base);
    FailureDoesNotPublish(base);
    Cancellation(base);
    CancelWithExclusiveWriter(base);
    ProtectionAndOrigin(base);
    HttpValidation(base);
    NativeEncryptedRanges(base);
    PartialCatalogs();
    OfficialCatalogPresentation();
    CustomSourceTransfers(base);
    Expect(std::filesystem::weakly_canonical(base).parent_path() ==
        std::filesystem::weakly_canonical(fixtureRoot), "fixture cleanup remains in explicitly owned directory");
    std::filesystem::remove_all(base);
    WSACleanup();
    std::cout << "wallpaper download tests passed\n";
}

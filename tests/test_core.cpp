#include "../src/crypto.h"
#include "../src/codec.h"
#include "../src/net.h"
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <random>
#include <chrono>
#include <thread>

static std::string hex(const uint8_t* p, size_t n) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; ++i) { s += d[p[i] >> 4]; s += d[p[i] & 15]; }
    return s;
}

static int failures = 0;
static void check(const char* name, const std::string& got, const std::string& want) {
    if (got == want) printf("[OK] %s\n", name);
    else { printf("[FAIL] %s\n  got : %s\n  want: %s\n", name, got.c_str(), want.c_str()); ++failures; }
}

int main() {
    uint8_t out[32];
    crypto::sha256("abc", 3, out);
    check("sha256 abc", hex(out, 32), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    crypto::sha256("", 0, out);
    check("sha256 empty", hex(out, 32), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    const char* msg = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    crypto::sha256(msg, strlen(msg), out);
    check("sha256 448bit", hex(out, 32), "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");

    crypto::hmacSha256("key", 3, "The quick brown fox jumps over the lazy dog", 43, out);
    check("hmac", hex(out, 32), "f7bc83f430538424b13298e6aa6fb143ef4d59a14946175997479dbc2d1a3cd8");

    crypto::pbkdf2HmacSha256("password", 8, "salt", 4, 1, out, 32);
    check("pbkdf2 it1", hex(out, 32), "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b");
    crypto::pbkdf2HmacSha256("password", 8, "salt", 4, 2, out, 32);
    check("pbkdf2 it2", hex(out, 32), "ae4d0c95af6b46d32d0adff928f06dd02a303f8ef3c251dfd6e2d85a95474c43");
    crypto::pbkdf2HmacSha256("password", 8, "salt", 4, 4096, out, 32);
    check("pbkdf2 it4096", hex(out, 32), "c5e478d59288c841aa530db6845c4c8d962893a001ce4e11a4963873aa98134a");
    uint8_t dk[64];
    crypto::pbkdf2HmacSha256("password", 8, "salt", 4, 4096, dk, 64);
    check("pbkdf2 64b", hex(dk, 64), "c5e478d59288c841aa530db6845c4c8d962893a001ce4e11a4963873aa98134af7ad98c1b458ce3fd74ca35beba3cda7b8d1038d6a87071b918f837405f3fe77");
    auto t0 = net::nowMs();
    uint8_t k[9 + 64];
    memset(k, 0, sizeof(k));
    net::HandshakeKeys hk;
    uint8_t cn[32], sn[32];
    for (int i = 0; i < 32; ++i) { cn[i] = uint8_t(i); sn[i] = uint8_t(255 - i); }
    net::deriveHandshakeKeys("senha-teste-123", cn, sn, hk);
    printf("[i] deriveHandshakeKeys 120k levou %llu ms\n", (unsigned long long)(net::nowMs() - t0));

    // ChaCha20 RFC 8439 2.4.2
    uint8_t key[32], nonce[12];
    for (int i = 0; i < 32; ++i) key[i] = uint8_t(i);
    memset(nonce, 0, sizeof(nonce));
    nonce[7] = 0x4a;
    const char* pt = "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen would be it.";
    uint8_t ct[256];
    crypto::chacha20Xor(key, nonce, 1, reinterpret_cast<const uint8_t*>(pt), ct, strlen(pt));
    std::string ctHex = hex(ct, 64);
    check("chacha20 rfc prefix", ctHex.substr(0, 32), "6e2e359a2568f98041ba0728dd0d6981");
    // RFC ciphertext full first 64 bytes: 6e2e359a2568f98041ba0728dd0d6981 e97e7aec1d4360c20a27afccfd9fae0b f91b65c5524733ab8f593dabcd62b357 1639d624e65152ab8f530c359f0861d8
    check("chacha20 rfc 64b", ctHex, "6e2e359a2568f98041ba0728dd0d6981e97e7aec1d4360c20a27afccfd9fae0bf91b65c5524733ab8f593dabcd62b3571639d624e65152ab8f530c359f0861d8");

    // LZ4 roundtrips
    std::mt19937 rng(12345);
    std::vector<size_t> sizes = {0, 1, 5, 12, 13, 14, 63, 64, 255, 1000, 16384, 65536, 150000};
    bool lzOk = true;
    for (size_t sz : sizes) {
        for (int pat = 0; pat < 5; ++pat) {
            std::vector<uint8_t> src(sz);
            for (size_t i = 0; i < sz; ++i) {
                if (pat == 0) src[i] = uint8_t(rng());
                else if (pat == 1) src[i] = 0;
                else if (pat == 2) src[i] = uint8_t("ABCD"[(i / 7) % 4]);
                else if (pat == 3) src[i] = uint8_t(i * 13 + (i >> 3));
                else src[i] = (i % 97 < 60) ? 0x20 : uint8_t(rng() & 7);
            }
            std::vector<uint8_t> comp(lz4MaxCompressedSize(sz) + 8);
            size_t cs = lz4Compress(src.data(), sz, comp.data(), comp.size());
            if (sz == 0) { if (cs != 0) { lzOk = false; printf("fail empty comp\n"); } continue; }
            if (cs == 0) { lzOk = false; printf("compress returned 0 sz=%zu pat=%d\n", sz, pat); continue; }
            std::vector<uint8_t> dec(sz + 16);
            size_t ds = lz4Decompress(comp.data(), cs, dec.data(), dec.size());
            if (ds != sz || memcmp(dec.data(), src.data(), sz) != 0) {
                lzOk = false;
                printf("lz4 mismatch sz=%zu pat=%d cs=%zu ds=%zu\n", sz, pat, cs, ds);
                break;
            }
        }
    }
    if (lzOk) printf("[OK] lz4 roundtrips\n"); else { printf("[FAIL] lz4\n"); ++failures; }

    // Tile compression perf & ratios
    {
        int w = 1920, h = 1080;
        std::vector<uint8_t> frame(size_t(w) * h * 4);
        for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) {
            uint8_t* p = &frame[(size_t(y) * w + x) * 4];
            bool line = (y % 37 == 0) || (x % 53 == 0);
            p[0] = line ? 30 : 245; p[1] = line ? 30 : 245; p[2] = line ? 30 : 245; p[3] = 255;
        }
        int tiles = 0; size_t rawTotal = 0, compTotal = 0;
        std::vector<uint8_t> tile(64 * 64 * 4), comp(lz4MaxCompressedSize(64 * 64 * 4));
        auto s0 = std::chrono::steady_clock::now();
        for (int ty = 0; ty < h; ty += 64) for (int tx = 0; tx < w; tx += 64) {
            int tw = (tx + 64 <= w) ? 64 : w - tx, th = (ty + 64 <= h) ? 64 : h - ty;
            for (int r = 0; r < th; ++r) memcpy(&tile[size_t(r) * tw * 4], &frame[((size_t(ty + r) * w) + tx) * 4], size_t(tw) * 4);
            size_t cs = lz4Compress(tile.data(), size_t(tw) * th * 4, comp.data(), comp.size());
            rawTotal += size_t(tw) * th * 4; compTotal += cs; ++tiles;
        }
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - s0).count();
        printf("[i] full 1080p: %d tiles, raw %zu KB, comp %zu KB (%.1fx), tempo %lld ms\n",
               tiles, rawTotal / 1024, compTotal / 1024, double(rawTotal) / double(compTotal), (long long)ms);
    }

    // Encrypted channel over loopback TCP
    if (net::init()) {
        std::wstring err;
        SOCKET ls = net::tcpListen(47999, err);
        if (ls == INVALID_SOCKET) { printf("[FAIL] listen: %ls\n", err.c_str()); ++failures; }
        else {
            std::thread srv([&] {
                SOCKET c = accept(ls, nullptr, nullptr);
                net::EncryptedChannel ch; ch.attach(c);
                uint8_t enc[32], np[4];
                for (int i = 0; i < 32; ++i) enc[i] = uint8_t(i + 1);
                for (int i = 0; i < 4; ++i) np[i] = uint8_t(0xA0 + i);
                ch.setKeys(enc, np, enc, np);
                uint16_t t; std::vector<uint8_t> p;
                bool ok = ch.recvMsg(t, p) && t == 77 && p.size() == 5 && memcmp(p.data(), "hello", 5) == 0;
                ch.sendMsg(78, reinterpret_cast<const uint8_t*>("world!"), 6);
                ch.sendMsg(79, nullptr, 0); // empty payload must work too
                net::closeSocket(c);
                if (!ok) { printf("[FAIL] server recv\n"); }
            });
            SOCKET cc = net::tcpConnect("127.0.0.1", 47999, 3000, err);
            if (cc == INVALID_SOCKET) { printf("[FAIL] connect loopback: %ls\n", err.c_str()); ++failures; }
            else {
                net::EncryptedChannel ch; ch.attach(cc);
                uint8_t enc[32], np[4];
                for (int i = 0; i < 32; ++i) enc[i] = uint8_t(i + 1);
                for (int i = 0; i < 4; ++i) np[i] = uint8_t(0xA0 + i);
                ch.setKeys(enc, np, enc, np);
                bool ok1 = ch.sendMsg(77, reinterpret_cast<const uint8_t*>("hello"), 5);
                uint16_t t = 0; std::vector<uint8_t> p;
                bool ok2 = ch.recvMsg(t, p) && t == 78 && p.size() == 6 && memcmp(p.data(), "world!", 6) == 0;
                uint16_t t3 = 0; std::vector<uint8_t> p3{1, 2, 3};
                bool ok3 = ch.recvMsg(t3, p3) && t3 == 79 && p3.empty();
                if (ok1 && ok2 && ok3) printf("[OK] encrypted channel (AES-256-GCM) loopback + empty payload\n");
                else { printf("[FAIL] encrypted channel %d %d %d\n", ok1, ok2, ok3); ++failures; }
                uint16_t t4 = 0; std::vector<uint8_t> p4;
                const bool ok4 = ch.failure().empty() && !ch.recvMsg(t4, p4) && !ch.failure().empty();
                printf(ok4 ? "[OK] cause of a lost connection\n" : "[FAIL] cause of a lost connection\n");
                if (!ok4) ++failures;
                net::closeSocket(cc);
            }
            srv.join();
            closesocket(ls);
        }
        net::cleanup();
    }

    printf(failures == 0 ? "\nTODOS OS TESTES PASSARAM\n" : "\n%d FALHA(S)\n", failures);
    return failures ? 1 : 0;
}

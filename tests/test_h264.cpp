// Round-trip test for the Media Foundation H.264 encoder/decoder used by LinceDesk.
#include "../src/h264.h"
#include <windows.h>
#include <cmath>
#include <cstdio>
#include <vector>

static int failures = 0;
static void check(bool ok, const char* what) {
    std::printf("[%s] %s\n", ok ? "OK" : "FALHOU", what);
    if (!ok) ++failures;
}

// Desktop-like synthetic frame: flat background, colored "windows", fine text-like stripes, moving box.
static void makeFrame(std::vector<uint8_t>& f, int w, int h, int t) {
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            uint8_t* p = &f[(size_t(y) * w + x) * 4];
            int b = 230, g = 230, r = 230;
            if (x > 100 && x < 700 && y > 80 && y < 500) { b = 255; g = 255; r = 255; if (((y / 3) % 4 == 0) && ((x / 5) % 3 != 0)) { b = g = r = 30; } }
            if (x > 750 && y > 200 && y < 700) { b = 180; g = 120; r = 40; }
            int bx = 200 + t * 12, by = 550;
            if (x >= bx && x < bx + 120 && y >= by && y < by + 120) { b = 40; g = 40; r = 220; }
            p[0] = uint8_t(b); p[1] = uint8_t(g); p[2] = uint8_t(r); p[3] = 255;
        }
    }
}

static double psnr(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, int w, int h) {
    double se = 0;
    for (size_t i = 0; i < size_t(w) * h; ++i)
        for (int c = 0; c < 3; ++c) { double d = double(a[i * 4 + c]) - double(b[i * 4 + c]); se += d * d; }
    double mse = se / (double(w) * h * 3);
    return mse <= 1e-9 ? 99.0 : 10.0 * std::log10(255.0 * 255.0 / mse);
}

static bool dec_ok(h264::Decoder& d, const std::vector<uint8_t>& au, int w, int h, std::vector<uint8_t>& out, bool& got) {
    return d.decode(au.data(), au.size(), w, h, out.data(), got);
}

int main() {
    // Color conversion alone (no codec) must be near-lossless.
    {
        const int w = 64, h = 48;
        std::vector<uint8_t> src(size_t(w) * h * 4), back(size_t(w) * h * 4);
        makeFrame(src, w, h, 0);
        for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) { uint8_t* p = &src[(size_t(y) * w + x) * 4]; p[0] = uint8_t(x * 4); p[1] = uint8_t(y * 5); p[2] = 128; }
        std::vector<uint8_t> yuv(size_t(w) * h * 3 / 2);
        h264::bgraToNv12(src.data(), w * 4, w, h, yuv.data(), w, yuv.data() + size_t(w) * h, w, w, h);
        h264::nv12ToBgra(yuv.data(), w, yuv.data() + size_t(w) * h, w, w, h, back.data(), w * 4);
        double p = psnr(src, back, w, h);
        std::printf("      PSNR conversao de cor: %.1f dB\n", p);
        check(p > 30.0, "conversao BGRA <-> NV12");
    }

    // The SIMD path must match the scalar one byte for byte (strips this narrow only use the scalar path).
    {
        const int w = 336, h = 32;
        std::vector<uint8_t> src(size_t(w) * h * 4), a(size_t(w) * h * 3 / 2), b(a.size()), ra(src.size()), rb(src.size());
        uint32_t x = 1;
        for (auto& v : src) { x = x * 1664525u + 1013904223u; v = uint8_t(x >> 24); if ((x >> 8) % 5 == 0) v = (x & 64) ? 255 : 0; }
        h264::bgraToNv12(src.data(), w * 4, w, h, a.data(), w, a.data() + size_t(w) * h, w, w, h);
        for (int c = 0; c < w; c += 6)
            h264::bgraToNv12(src.data() + c * 4, w * 4, 6, h, b.data() + c, w, b.data() + size_t(w) * h + c, w, 6, h);
        check(a == b, "BGRA -> NV12: SIMD igual ao escalar");
        for (size_t i = 0; i < a.size(); ++i) a[i] = src[i]; // any YUV combination, including out-of-gamut
        h264::nv12ToBgra(a.data(), w, a.data() + size_t(w) * h, w, w, h, ra.data(), w * 4);
        for (int c = 0; c < w; c += 14)
            h264::nv12ToBgra(a.data() + c, w, a.data() + size_t(w) * h + c, w, 14, h, rb.data() + c * 4, w * 4);
        check(ra == rb, "NV12 -> BGRA: SIMD igual ao escalar");
    }

    {
        auto look = [](h264::Codec c, std::vector<uint8_t> au) { bool k = false, s = false; h264::inspectAccessUnit(c, au, k, s); return int(k) + 2 * int(s); };
        check(look(h264::Codec::HEVC, { 0, 0, 0, 1, 0x40, 1, 0, 0, 0, 1, 0x42, 1, 9, 0, 0, 1, 0x26, 1, 9 }) == 3 && // VPS, SPS, IDR_W_RADL
              look(h264::Codec::HEVC, { 0, 0, 1, 0x28, 1, 9 }) == 1 && look(h264::Codec::HEVC, { 0, 0, 1, 0x02, 1, 9 }) == 0 &&
              look(h264::Codec::H264, { 0, 0, 0, 1, 0x67, 1, 0, 0, 1, 0x65, 9 }) == 3 && look(h264::Codec::H264, { 0, 0, 1, 0x41, 9 }) == 0,
              "quadro-chave e cabecalhos em H.264 e H.265");
    }

    check(h264::decoderAvailable(), "decodificador H.264 disponivel");

    const int w = 1366, h = 768, fps = 30, frames = 30;
    h264::Encoder enc;
    std::wstring err;
    bool encOk = enc.init(w, h, fps, 4000, err);
    if (!encOk) std::wprintf(L"      erro: %ls\n", err.c_str());
    else std::wprintf(L"      codificador: %ls (codificado %dx%d)\n", enc.name().c_str(), enc.codedWidth(), enc.codedHeight());
    check(encOk, "inicializar codificador (1366x768, nao multiplo de 16)");
    if (!encOk) return 1;

    h264::Decoder dec;
    bool decOk = dec.init(enc.codedWidth(), enc.codedHeight(), err);
    if (!decOk) std::wprintf(L"      erro: %ls\n", err.c_str());
    check(decOk, "inicializar decodificador");
    if (!decOk) return 1;

    std::vector<uint8_t> src(size_t(w) * h * 4), out(size_t(w) * h * 4), au;
    size_t totalBytes = 0;
    int decoded = 0, keyCount = 0;
    double lastPsnr = 0, minPsnr = 99;
    LARGE_INTEGER fq, t0, t1;
    QueryPerformanceFrequency(&fq);
    double encMs = 0, decMs = 0;
    for (int i = 0; i < frames; ++i) {
        makeFrame(src, w, h, i);
        bool key = false;
        QueryPerformanceCounter(&t0);
        bool ok = enc.encode(src.data(), w * 4, i == 0 || i == 20, au, key);
        QueryPerformanceCounter(&t1);
        encMs += double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(fq.QuadPart);
        if (!ok) { check(false, "codificar quadro"); return 1; }
        if (key) ++keyCount;
        totalBytes += au.size();
        if (au.empty()) continue;
        bool got = false;
        QueryPerformanceCounter(&t0);
        ok = dec.decode(au.data(), au.size(), w, h, out.data(), got);
        QueryPerformanceCounter(&t1);
        decMs += double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(fq.QuadPart);
        if (!ok) { check(false, "decodificar quadro"); return 1; }
        if (got) {
            ++decoded;
            lastPsnr = psnr(src, out, w, h);
            if (i >= 3) minPsnr = std::min(minPsnr, lastPsnr);
        }
    }
    // The NV12 output (drawn by the video card) must be the same picture as the BGRA one, odd sizes included.
    {
        h264::Encoder e2;
        h264::Decoder a, b;
        const int ow = 641, oh = 361;
        std::vector<uint8_t> s2(size_t(ow) * oh * 4), o1(s2.size()), o2(s2.size()), nv(h264::nv12Size(ow, oh));
        makeFrame(s2, ow, oh, 0);
        bool key = false, g1 = false, g2 = false;
        bool ok = e2.init(ow, oh, fps, 4000, err) && a.init(e2.codedWidth(), e2.codedHeight(), err) && b.init(e2.codedWidth(), e2.codedHeight(), err) &&
                  e2.encode(s2.data(), ow * 4, true, au, key) && a.decode(au.data(), au.size(), ow, oh, o1.data(), g1) &&
                  b.decode(au.data(), au.size(), ow, oh, nv.data(), g2, true) && g1 && g2;
        if (ok) h264::nv12ToBgra(nv.data(), ow, nv.data() + size_t(ow) * oh, ow + 1, ow, oh, o2.data(), ow * 4);
        check(ok && o1 == o2, "saida NV12 igual a BGRA");
    }
    std::printf("      quadros decodificados: %d de %d | keyframes: %d\n", decoded, frames, keyCount);
    std::printf("      tamanho medio: %.1f KB/quadro (%.2f Mbps a %d fps)\n", double(totalBytes) / frames / 1024.0,
                double(totalBytes) * 8.0 / frames * fps / 1e6, fps);
    std::printf("      tempo medio: codificar %.1f ms | decodificar %.1f ms\n", encMs / frames, decMs / std::max(1, decoded));
    std::printf("      PSNR ultimo quadro: %.1f dB | minimo apos aquecimento: %.1f dB\n", lastPsnr, minPsnr);
    check(decoded >= frames - 1, "baixa latencia: um quadro entra, um quadro sai");
    check(keyCount >= 2, "keyframe forcado sob demanda");
    check(minPsnr > 28.0, "qualidade da imagem decodificada (PSNR > 28 dB)");
    double raw = double(w) * h * 4;
    check(double(totalBytes) / frames < raw / 20.0, "compressao mais de 20x menor que o bruto");

    // Dynamic bitrate change must be accepted while streaming.
    check(enc.setBitrate(1500), "alterar bitrate durante a transmissao");

    // Video card when present (falls back to the CPU otherwise): same one in, one out contract.
    {
        h264::Encoder gpu;
        h264::Decoder d2;
        bool ok = gpu.init(w, h, fps, 4000, err, true) && d2.init(gpu.codedWidth(), gpu.codedHeight(), err);
        std::wprintf(L"      com placa de video permitida: %ls (%ls)\n", gpu.name().c_str(), gpu.hardware() ? L"GPU" : L"CPU");
        double worst = 99;
        int n = 0;
        for (int i = 0; ok && i < 20; ++i) {
            makeFrame(src, w, h, i);
            bool key = false, got = false;
            ok = gpu.encode(src.data(), w * 4, i == 0 || i == 10, au, key) && !au.empty() && (key || (i != 0 && i != 10)) &&
                 dec_ok(d2, au, w, h, out, got);
            if (got) { ++n; if (i >= 3) worst = std::min(worst, psnr(src, out, w, h)); }
            if (i == 12) ok = ok && gpu.setBitrate(2500);
        }
        std::printf("      PSNR minimo: %.1f dB\n", worst);
        check(ok && n == 20 && worst > 28.0, "codificar com placa de video permitida");
    }

    // H.265 needs a capable video card (and the HEVC extension to decode): checked where they exist, e.g. not on CI.
    {
        h264::Encoder gpu;
        h264::Decoder d2;
        const bool encodes = gpu.init(w, h, fps, 2600, err, true, h264::Codec::HEVC);
        if (encodes) std::wprintf(L"      H.265 codifica: %ls\n", gpu.name().c_str());
        else std::wprintf(L"      H.265 nao codifica aqui: %ls\n", err.c_str());
        const h264::HevcSupport s = h264::hevcDecodeSupport();
        std::printf("      H.265 decodifica: %s\n", s == h264::HevcSupport::Ok ? "sim" : s == h264::HevcSupport::NoExtension ? "nao, falta a extensao HEVC" : "nao, a placa de video nao suporta");
        check(encodes == gpu.ready() && (!encodes || gpu.hardware()), "H.265 so com placa de video");
        if (encodes && s == h264::HevcSupport::Ok) {
            bool ok = d2.init(gpu.codedWidth(), gpu.codedHeight(), err, h264::Codec::HEVC);
            double worst = 99;
            int n = 0;
            for (int i = 0; ok && i < 20; ++i) {
                makeFrame(src, w, h, i);
                bool key = false, got = false;
                ok = gpu.encode(src.data(), w * 4, i == 0 || i == 10, au, key) && !au.empty() && (key || (i != 0 && i != 10)) &&
                     dec_ok(d2, au, w, h, out, got);
                if (got) { ++n; if (i >= 3) worst = std::min(worst, psnr(src, out, w, h)); }
            }
            std::printf("      H.265 PSNR minimo: %.1f dB\n", worst);
            check(ok && n == 20 && worst > 28.0, "ida e volta em H.265");
        } else {
            std::printf("[PULADO] ida e volta em H.265\n");
        }
    }

    dec.shutdown();
    enc.shutdown();
    std::printf(failures ? "\nH264 FALHOU\n" : "\nH264 OK\n");
    return failures ? 1 : 0;
}

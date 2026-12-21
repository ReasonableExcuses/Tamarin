#include <chrono>
#include <cstdint>
#include <cstdio>
#include <vector>

static inline uint32_t pack_rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    return uint32_t(r) | (uint32_t(g) << 8) | (uint32_t(b) << 16) | (uint32_t(a) << 24);
}
static inline int qoi_hash(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    return int((uint32_t(r) * 3u + uint32_t(g) * 5u + uint32_t(b) * 7u + uint32_t(a) * 11u) & 63u);
}

static int qoi_encode(const uint8_t* pixels, int width, int height, uint8_t* outBuf, int outCap) {
    if (width <= 0 || height <= 0) return -1;
    int64_t numPixelsL = int64_t(width) * int64_t(height);
    if (numPixelsL <= 0 || numPixelsL > 67108864LL) return -1;
    int pxLen = int(numPixelsL) * 4;
    if (outCap < 22) return -1;

    outBuf[0] = 'q'; outBuf[1] = 'o'; outBuf[2] = 'i'; outBuf[3] = 'f';
    outBuf[4] = (width >> 24) & 255; outBuf[5] = (width >> 16) & 255;
    outBuf[6] = (width >> 8) & 255;  outBuf[7] = width & 255;
    outBuf[8] = (height >> 24) & 255; outBuf[9] = (height >> 16) & 255;
    outBuf[10] = (height >> 8) & 255; outBuf[11] = height & 255;
    outBuf[12] = 4; outBuf[13] = 0;

    uint32_t index[64]{};
    uint8_t pr = 0, pg = 0, pb = 0, pa = 255;
    uint32_t prevPx = pack_rgba(pr, pg, pb, pa);
    int run = 0, p = 14, maxP = outCap - 8, lastOff = pxLen - 4;

    for (int off = 0; off < pxLen; off += 4) {
        if (p + 5 > maxP) return -1;
        uint8_t r = pixels[off], g = pixels[off + 1], b = pixels[off + 2], a = pixels[off + 3];
        uint32_t curPx = pack_rgba(r, g, b, a);
        if (curPx == prevPx) {
            ++run;
            if (run == 62 || off == lastOff) {
                outBuf[p++] = uint8_t(192 + (run - 1));
                run = 0;
            }
        } else {
            if (run > 0) {
                outBuf[p++] = uint8_t(192 + (run - 1));
                run = 0;
            }
            int idx = qoi_hash(r, g, b, a);
            if (index[idx] == curPx) {
                outBuf[p++] = uint8_t(idx);
            } else {
                index[idx] = curPx;
                if (a == pa) {
                    int vr = int(r) - int(pr), vg = int(g) - int(pg), vb = int(b) - int(pb);
                    int vgr = vr - vg, vgb = vb - vg;
                    if (vr > -3 && vr < 2 && vg > -3 && vg < 2 && vb > -3 && vb < 2) {
                        outBuf[p++] = uint8_t(64 | ((vr + 2) << 4) | ((vg + 2) << 2) | (vb + 2));
                    } else if (vgr > -9 && vgr < 8 && vg > -33 && vg < 32 && vgb > -9 && vgb < 8) {
                        outBuf[p++] = uint8_t(128 | (vg + 32));
                        outBuf[p++] = uint8_t(((vgr + 8) << 4) | (vgb + 8));
                    } else {
                        outBuf[p++] = 254; outBuf[p++] = r; outBuf[p++] = g; outBuf[p++] = b;
                    }
                } else {
                    outBuf[p++] = 255; outBuf[p++] = r; outBuf[p++] = g; outBuf[p++] = b; outBuf[p++] = a;
                }
            }
            pr = r; pg = g; pb = b; pa = a; prevPx = curPx;
        }
    }
    for (int i = 0; i < 7; ++i) outBuf[p + i] = 0;
    outBuf[p + 7] = 1;
    return p + 8;
}

static int qoi_decode(const uint8_t* data, int dataLen, uint8_t* outPx, int outCap, int& outW, int& outH) {
    if (dataLen < 22) return -1;
    if (data[0] != 'q' || data[1] != 'o' || data[2] != 'i' || data[3] != 'f') return -1;
    uint32_t w = (uint32_t(data[4]) << 24) | (uint32_t(data[5]) << 16) | (uint32_t(data[6]) << 8) | data[7];
    uint32_t h = (uint32_t(data[8]) << 24) | (uint32_t(data[9]) << 16) | (uint32_t(data[10]) << 8) | data[11];
    uint8_t ch = data[12], cs = data[13];
    if (w == 0 || h == 0 || (ch != 3 && ch != 4) || cs > 1) return -1;
    uint64_t pixelsTotal = uint64_t(w) * uint64_t(h);
    if (pixelsTotal == 0 || pixelsTotal > 67108864ULL) return -1;
    uint64_t needed = pixelsTotal * 4ULL;
    if (needed > uint64_t(outCap)) return -1;
    int endOff = dataLen - 8;
    for (int i = 0; i < 7; ++i) if (data[endOff + i] != 0) return -1;
    if (data[endOff + 7] != 1) return -1;

    outW = int(w); outH = int(h);
    int pxLen = int(needed), chunksEnd = endOff, p = 14;
    uint32_t index[64]{};
    uint8_t r = 0, g = 0, b = 0, a = 255;
    int run = 0;
    for (int off = 0; off < pxLen; off += 4) {
        if (run > 0) {
            --run;
        } else if (p < chunksEnd) {
            uint8_t b1 = data[p++];
            if (b1 == 254) {
                if (p + 3 > chunksEnd) return -1;
                r = data[p++]; g = data[p++]; b = data[p++];
            } else if (b1 == 255) {
                if (p + 4 > chunksEnd) return -1;
                r = data[p++]; g = data[p++]; b = data[p++]; a = data[p++];
            } else {
                uint8_t op = b1 & 192;
                if (op == 0) {
                    uint32_t px = index[b1];
                    r = px & 255; g = (px >> 8) & 255; b = (px >> 16) & 255; a = (px >> 24) & 255;
                } else if (op == 64) {
                    r = uint8_t(r + ((b1 >> 4) & 3) - 2);
                    g = uint8_t(g + ((b1 >> 2) & 3) - 2);
                    b = uint8_t(b + (b1 & 3) - 2);
                } else if (op == 128) {
                    if (p + 1 > chunksEnd) return -1;
                    uint8_t b2 = data[p++];
                    int vg = int(b1 & 63) - 32;
                    r = uint8_t(r + vg - 8 + ((b2 >> 4) & 15));
                    g = uint8_t(g + vg);
                    b = uint8_t(b + vg - 8 + (b2 & 15));
                } else {
                    run = int(b1 & 63);
                    if (run == 62 || run == 63) return -1;
                }
            }
            index[qoi_hash(r, g, b, a)] = pack_rgba(r, g, b, a);
        }
        outPx[off] = r; outPx[off + 1] = g; outPx[off + 2] = b; outPx[off + 3] = a;
    }
    return pxLen;
}

static uint64_t fnv1a(const uint8_t* data, int n) {
    uint64_t h = 14695981039346656037ULL;
    for (int i = 0; i < n; ++i) { h ^= data[i]; h *= 1099511628211ULL; }
    return h;
}

int main() {
    constexpr int W = 1024, H = 1024, pxLen = W * H * 4, maxEnc = pxLen + W * H + 32, reps = 10;
    std::vector<uint8_t> src(pxLen), enc(maxEnc), dec(pxLen);
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            int off = (y * W + x) * 4;
            if ((x & 31) < 12 && (y & 31) < 12) {
                src[off] = 40; src[off + 1] = 120; src[off + 2] = 200; src[off + 3] = 255;
            } else {
                src[off] = uint8_t((x + y) & 255);
                src[off + 1] = uint8_t((x * 3) & 255);
                src[off + 2] = uint8_t((y * 5) & 255);
                src[off + 3] = uint8_t(((x ^ y) & 15) == 0 ? 180 : 255);
            }
        }
    }
    int encLen = 0;
    auto t0 = std::chrono::steady_clock::now();
    for (int r = 0; r < reps; ++r) encLen = qoi_encode(src.data(), W, H, enc.data(), maxEnc);
    auto t1 = std::chrono::steady_clock::now();
    if (encLen <= 0) return 1;

    int outW = 0, outH = 0, decLen = 0;
    auto t2 = std::chrono::steady_clock::now();
    for (int r = 0; r < reps; ++r) decLen = qoi_decode(enc.data(), encLen, dec.data(), pxLen, outW, outH);
    auto t3 = std::chrono::steady_clock::now();
    if (decLen != pxLen || src != dec) return 2;

    double encMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    double decMs = std::chrono::duration<double, std::milli>(t3 - t2).count();
    double rawMB = (double(pxLen) * reps) / (1024.0 * 1024.0);
    std::printf("cpp20_qoi: enc_bytes=%d enc_hash=%llx enc_ms=%.4f enc_MBs=%.2f dec_ms=%.4f dec_MBs=%.2f\n",
                encLen, (unsigned long long)fnv1a(enc.data(), encLen),
                encMs, rawMB / (encMs / 1000.0), decMs, rawMB / (decMs / 1000.0));
    return 0;
}

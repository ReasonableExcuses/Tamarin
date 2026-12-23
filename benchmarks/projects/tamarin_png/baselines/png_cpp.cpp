// Fair apples-to-apples Clang C++20 baseline for tamarin_png.
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

static constexpr uint64_t MAX_PIXELS = 16777216ULL;
static constexpr int MAX_HUFF_BITS = 15;
static constexpr int MAX_LCODES = 286;
static constexpr int MAX_DCODES = 30;
static constexpr int LZ_HASH_SIZE = 32768;
static constexpr int LZ_HASH_MASK = 32767;
static constexpr int LZ_WINDOW = 32768;

static void init_crc32_table(uint32_t tab[256]) {
    for (uint32_t n = 0; n < 256; ++n) {
        uint32_t c = n;
        for (int k = 0; k < 8; ++k) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1u)) : (c >> 1u);
        tab[n] = c;
    }
}

static uint32_t crc32_update(uint32_t crc, const uint8_t* data, size_t start, size_t count, const uint32_t tab[256]) {
    uint32_t c = crc;
    for (size_t i = start; i < start + count; ++i) c = tab[(c ^ data[i]) & 255u] ^ (c >> 8u);
    return c;
}

static uint32_t adler32_compute(const uint8_t* data, size_t n) {
    uint32_t s1 = 1, s2 = 0;
    size_t i = 0;
    while (i < n) {
        size_t end = i + (n - i > 5552 ? 5552 : n - i);
        for (; i < end; ++i) { s1 += data[i]; s2 += s1; }
        s1 %= 65521u; s2 %= 65521u;
    }
    return (s2 << 16u) | s1;
}

static uint64_t fnv1a(const uint8_t* data, size_t n) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < n; ++i) { h ^= data[i]; h *= 1099511628211ULL; }
    return h;
}

static uint32_t read_be32(const uint8_t* b, size_t o) {
    return ((uint32_t)b[o] << 24) | ((uint32_t)b[o + 1] << 16) | ((uint32_t)b[o + 2] << 8) | b[o + 3];
}
static void write_be32(uint8_t* b, size_t o, uint32_t v) {
    b[o] = (uint8_t)(v >> 24); b[o + 1] = (uint8_t)(v >> 16); b[o + 2] = (uint8_t)(v >> 8); b[o + 3] = (uint8_t)v;
}

static uint8_t paeth_predictor(int a, int b, int c) {
    int pa = b - c, pb = a - c, pc = pa + pb;
    if (pa < 0) pa = -pa;
    if (pb < 0) pb = -pb;
    if (pc < 0) pc = -pc;
    if (pa <= pb && pa <= pc) return (uint8_t)a;
    if (pb <= pc) return (uint8_t)b;
    return (uint8_t)c;
}

static void filter_image_rgba(const uint8_t* rgba, int w, int h, uint8_t* filtered) {
    size_t stride = (size_t)w * 4, outRow = stride + 1;
    for (size_t y = 0; y < (size_t)h; ++y) {
        size_t sb = y * stride, db = y * outRow, pb = y > 0 ? sb - stride : 0;
        uint8_t ft = y > 0 ? 4 : 1;
        filtered[db] = ft;
        if (ft == 1) {
            for (size_t x = 0; x < stride; ++x)
                filtered[db + 1 + x] = (uint8_t)(rgba[sb + x] - (x >= 4 ? rgba[sb + x - 4] : 0));
        } else {
            for (size_t x = 0; x < 4; ++x)
                filtered[db + 1 + x] = (uint8_t)(rgba[sb + x] - paeth_predictor(0, rgba[pb + x], 0));
            for (size_t x = 4; x < stride; ++x) {
                int l = rgba[sb + x - 4], u = rgba[pb + x], ul = rgba[pb + x - 4];
                filtered[db + 1 + x] = (uint8_t)(rgba[sb + x] - paeth_predictor(l, u, ul));
            }
        }
    }
}

static bool unfilter_image_rgba(const uint8_t* filtered, int w, int h, uint8_t* out) {
    size_t stride = (size_t)w * 4, inRow = stride + 1;
    for (size_t y = 0; y < (size_t)h; ++y) {
        size_t sb = y * inRow, db = y * stride, pb = y > 0 ? db - stride : 0;
        uint8_t ft = filtered[sb];
        if (ft == 0) std::memcpy(out + db, filtered + sb + 1, stride);
        else if (ft == 1) for (size_t x = 0; x < stride; ++x) out[db + x] = (uint8_t)(filtered[sb + 1 + x] + (x >= 4 ? out[db + x - 4] : 0));
        else if (ft == 2) for (size_t x = 0; x < stride; ++x) out[db + x] = (uint8_t)(filtered[sb + 1 + x] + (y > 0 ? out[pb + x] : 0));
        else if (ft == 3) for (size_t x = 0; x < stride; ++x) {
            int l = x >= 4 ? out[db + x - 4] : 0, u = y > 0 ? out[pb + x] : 0;
            out[db + x] = (uint8_t)(filtered[sb + 1 + x] + ((l + u) >> 1));
        } else if (ft == 4) {
            if (y == 0) {
                uint8_t lr = 0, lg = 0, lb = 0, la = 0;
                for (size_t x = 0; x < stride; x += 4) {
                    size_t s = sb + 1 + x, d = db + x;
                    lr = (uint8_t)(filtered[s] + lr); lg = (uint8_t)(filtered[s + 1] + lg);
                    lb = (uint8_t)(filtered[s + 2] + lb); la = (uint8_t)(filtered[s + 3] + la);
                    out[d] = lr; out[d + 1] = lg; out[d + 2] = lb; out[d + 3] = la;
                }
            } else {
                int lr = 0, lg = 0, lb = 0, la = 0, ulr = 0, ulg = 0, ulb = 0, ula = 0;
                for (size_t x = 0; x < stride; x += 4) {
                    size_t s = sb + 1 + x, p = pb + x, d = db + x;
                    int ur = out[p], ug = out[p + 1], ub = out[p + 2], ua = out[p + 3];
                    uint8_t nr = (uint8_t)(filtered[s] + paeth_predictor(lr, ur, ulr));
                    uint8_t ng = (uint8_t)(filtered[s + 1] + paeth_predictor(lg, ug, ulg));
                    uint8_t nb = (uint8_t)(filtered[s + 2] + paeth_predictor(lb, ub, ulb));
                    uint8_t na = (uint8_t)(filtered[s + 3] + paeth_predictor(la, ua, ula));
                    out[d] = nr; out[d + 1] = ng; out[d + 2] = nb; out[d + 3] = na;
                    lr = nr; lg = ng; lb = nb; la = na; ulr = ur; ulg = ug; ulb = ub; ula = ua;
                }
            }
        } else return false;
    }
    return true;
}

static uint32_t reverse_bits(uint32_t v, int n) {
    uint32_t r = 0;
    for (int i = 0; i < n; ++i) { r = (r << 1) | (v & 1); v >>= 1; }
    return r;
}

struct BitWriter { uint64_t buf = 0; int cnt = 0; size_t pos = 0, cap = 0; bool ovf = false; };
static inline void bw_put(BitWriter& bw, uint8_t* out, uint32_t bits, int n) {
    bw.buf |= (uint64_t)bits << bw.cnt; bw.cnt += n;
    while (bw.cnt >= 8) {
        if (bw.pos >= bw.cap) { bw.ovf = true; return; }
        out[bw.pos++] = (uint8_t)bw.buf; bw.buf >>= 8; bw.cnt -= 8;
    }
}

static const int kLenBase[29] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
static const int kLenExtra[29] = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
static const int kDistBase[30] = {1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
static const int kDistExtra[30] = {0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};

static inline int lz_hash3(const uint8_t* s, size_t p) {
    uint32_t h = (((uint32_t)s[p] << 10) ^ ((uint32_t)s[p + 1] << 5) ^ s[p + 2]) * 2654435761u;
    return (int)((h >> 17) & LZ_HASH_MASK);
}

static size_t zlib_deflate_fixed(const uint8_t* src, size_t srcLen, uint8_t* out, size_t outCap,
                                 int* hashHead, const uint32_t litC[288], const int litL[288]) {
    if (outCap < 8) return 0;
    out[0] = 120; out[1] = 156;
    std::memset(hashHead, -1, LZ_HASH_SIZE * sizeof(int));
    BitWriter bw; bw.pos = 2; bw.cap = outCap - 4;
    bw_put(bw, out, 3, 3);
    size_t pos = 0;
    while (pos < srcLen) {
        int bestLen = 0, bestDist = 0;
        if (srcLen - pos >= 3) {
            int h = lz_hash3(src, pos);
            int cand = hashHead[h];
            hashHead[h] = (int)pos;
            if (cand >= 0) {
                size_t dist = pos - (size_t)cand;
                if (dist > 0 && dist <= LZ_WINDOW) {
                    size_t maxLen = srcLen - pos > 258 ? 258 : srcLen - pos;
                    size_t ml = 0;
                    while (ml < maxLen && src[(size_t)cand + ml] == src[pos + ml]) ++ml;
                    if (ml >= 3) { bestLen = (int)ml; bestDist = (int)dist; }
                }
            }
        }
        if (bestLen >= 3) {
            int lsym = 0;
            for (int i = 0; i < 29; ++i) {
                int hi = i == 28 ? 258 : kLenBase[i + 1] - 1;
                if (bestLen >= kLenBase[i] && bestLen <= hi) { lsym = i; break; }
            }
            bw_put(bw, out, litC[257 + lsym], litL[257 + lsym]);
            if (kLenExtra[lsym]) bw_put(bw, out, (uint32_t)(bestLen - kLenBase[lsym]), kLenExtra[lsym]);
            int dsym = 0;
            for (int i = 0; i < 30; ++i) {
                int hi = i == 29 ? 32768 : kDistBase[i + 1] - 1;
                if (bestDist >= kDistBase[i] && bestDist <= hi) { dsym = i; break; }
            }
            bw_put(bw, out, reverse_bits((uint32_t)dsym, 5), 5);
            if (kDistExtra[dsym]) bw_put(bw, out, (uint32_t)(bestDist - kDistBase[dsym]), kDistExtra[dsym]);
            pos += (size_t)bestLen;
        } else {
            bw_put(bw, out, litC[src[pos]], litL[src[pos]]);
            ++pos;
        }
        if (bw.ovf) return 0;
    }
    bw_put(bw, out, litC[256], litL[256]);
    if (bw.cnt > 0) { if (bw.pos >= bw.cap) return 0; out[bw.pos++] = (uint8_t)bw.buf; }
    write_be32(out, bw.pos, adler32_compute(src, srcLen));
    return bw.pos + 4;
}

struct BitReader { uint64_t buf = 0; int cnt = 0; size_t pos = 0, end = 0; };
static inline bool br_read(BitReader& br, const uint8_t* data, int n, uint32_t& out) {
    if (n == 0) { out = 0; return true; }
    while (br.cnt < n) {
        if (br.pos >= br.end) return false;
        br.buf |= (uint64_t)data[br.pos++] << br.cnt; br.cnt += 8;
    }
    out = (uint32_t)(br.buf & ((1ULL << n) - 1));
    br.buf >>= n; br.cnt -= n;
    return true;
}

struct HuffTable { int count[16]{}, sym[288]{}; };
static bool huff_build(HuffTable& ht, const int* lens, int n) {
    std::memset(ht.count, 0, sizeof(ht.count));
    for (int i = 0; i < n; ++i) { if (lens[i] < 0 || lens[i] > MAX_HUFF_BITS) return false; ht.count[lens[i]]++; }
    if (ht.count[0] == n) return true;
    int left = 1;
    for (int l = 1; l <= MAX_HUFF_BITS; ++l) { left = (left << 1) - ht.count[l]; if (left < 0) return false; }
    int offs[16]{};
    for (int l = 1; l < MAX_HUFF_BITS; ++l) offs[l + 1] = offs[l] + ht.count[l];
    for (int s = 0; s < n; ++s) if (lens[s]) ht.sym[offs[lens[s]]++] = s;
    return true;
}
static inline bool huff_decode(BitReader& br, const uint8_t* data, const HuffTable& ht, int& out) {
    int code = 0, first = 0, idx = 0;
    uint64_t bbuf = br.buf;
    int bcnt = br.cnt;
    size_t bpos = br.pos, end = br.end;
    for (int l = 1; l <= MAX_HUFF_BITS; ++l) {
        if (bcnt == 0) {
            if (bpos >= end) return false;
            bbuf = data[bpos++];
            bcnt = 8;
        }
        code |= (int)(bbuf & 1u);
        bbuf >>= 1;
        --bcnt;
        int c = ht.count[l];
        if (code - c < first) {
            br.buf = bbuf; br.cnt = bcnt; br.pos = bpos;
            out = ht.sym[idx + (code - first)];
            return true;
        }
        idx += c; first = (first + c) << 1; code <<= 1;
    }
    br.buf = bbuf; br.cnt = bcnt; br.pos = bpos;
    return false;
}

static bool inflate_codes(BitReader& br, const uint8_t* data, const HuffTable& lt, const HuffTable& dt,
                          uint8_t* out, size_t outCap, size_t& outPos) {
    size_t op = outPos;
    for (;;) {
        int sym = 0; if (!huff_decode(br, data, lt, sym) || sym < 0 || sym > 285) { outPos = op; return false; }
        if (sym < 256) { if (op >= outCap) { outPos = op; return false; } out[op++] = (uint8_t)sym; }
        else if (sym == 256) { outPos = op; return true; }
        else {
            int li = sym - 257; uint32_t ex = 0;
            if (!br_read(br, data, kLenExtra[li], ex)) { outPos = op; return false; }
            size_t ml = (size_t)kLenBase[li] + ex;
            int ds = 0; if (!huff_decode(br, data, dt, ds) || ds < 0 || ds >= 30) { outPos = op; return false; }
            uint32_t dex = 0; if (!br_read(br, data, kDistExtra[ds], dex)) { outPos = op; return false; }
            size_t dist = (size_t)kDistBase[ds] + dex;
            if (dist == 0 || dist > op || ml > outCap - op) { outPos = op; return false; }
            size_t srcOff = op - dist;
            for (size_t k = 0; k < ml; ++k) { out[op + k] = out[srcOff + k]; }
            op += ml;
        }
    }
}

static bool zlib_inflate(const uint8_t* data, size_t dataLen, uint8_t* out, size_t outCap, size_t& outLen) {
    if (dataLen < 6) return false;
    uint8_t cmf = data[0], flg = data[1];
    if ((cmf & 15) != 8 || (cmf >> 4) > 7 || (((uint32_t)cmf << 8) + flg) % 31 != 0 || (flg & 32)) return false;
    BitReader br; br.pos = 2; br.end = dataLen - 4;
    size_t outPos = 0; uint32_t bfinal = 0;
    while (!bfinal) {
        uint32_t btype = 0;
        if (!br_read(br, data, 1, bfinal) || !br_read(br, data, 2, btype)) return false;
        if (btype == 0) {
            int drop = br.cnt & 7; if (drop) { br.buf >>= drop; br.cnt -= drop; }
            uint8_t h[4]; for (int i = 0; i < 4; ++i) { uint32_t b; if (!br_read(br, data, 8, b)) return false; h[i] = (uint8_t)b; }
            uint32_t sl = h[0] | ((uint32_t)h[1] << 8), nl = h[2] | ((uint32_t)h[3] << 8);
            if ((sl ^ nl) != 65535u || sl > outCap - outPos) return false;
            for (size_t i = 0; i < sl; ++i) { uint32_t b; if (!br_read(br, data, 8, b)) return false; out[outPos++] = (uint8_t)b; }
        } else if (btype == 1) {
            int ll[288], dl[32];
            for (int i = 0; i <= 143; ++i) ll[i] = 8;
            for (int i = 144; i <= 255; ++i) ll[i] = 9;
            for (int i = 256; i <= 279; ++i) ll[i] = 7;
            for (int i = 280; i <= 287; ++i) ll[i] = 8;
            for (int i = 0; i < 32; ++i) dl[i] = 5;
            HuffTable lt, dt;
            if (!huff_build(lt, ll, 288) || !huff_build(dt, dl, 32)) return false;
            if (!inflate_codes(br, data, lt, dt, out, outCap, outPos)) return false;
        } else if (btype == 2) {
            uint32_t hr, dr, cr;
            if (!br_read(br, data, 5, hr) || !br_read(br, data, 5, dr) || !br_read(br, data, 4, cr)) return false;
            int nl = (int)hr + 257, nd = (int)dr + 1, nc = (int)cr + 4;
            if (nl > MAX_LCODES || nd > MAX_DCODES) return false;
            static const int ord[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
            int cl[19]{}; for (int i = 0; i < nc; ++i) { uint32_t v; if (!br_read(br, data, 3, v)) return false; cl[ord[i]] = (int)v; }
            HuffTable ct; if (!huff_build(ct, cl, 19)) return false;
            int lens[316]{}; int idx = 0, tot = nl + nd;
            while (idx < tot) {
                int s = 0; if (!huff_decode(br, data, ct, s)) return false;
                if (s < 16) lens[idx++] = s;
                else {
                    int rv = 0, rc = 0; uint32_t ex = 0;
                    if (s == 16) { if (idx == 0 || !br_read(br, data, 2, ex)) return false; rv = lens[idx - 1]; rc = 3 + (int)ex; }
                    else if (s == 17) { if (!br_read(br, data, 3, ex)) return false; rc = 3 + (int)ex; }
                    else { if (!br_read(br, data, 7, ex)) return false; rc = 11 + (int)ex; }
                    if (idx + rc > tot) return false;
                    for (int r = 0; r < rc; ++r) lens[idx++] = rv;
                }
            }
            if (lens[256] == 0) return false;
            HuffTable lt, dt;
            if (!huff_build(lt, lens, nl) || !huff_build(dt, lens + nl, nd)) return false;
            if (!inflate_codes(br, data, lt, dt, out, outCap, outPos)) return false;
        } else return false;
    }
    if (adler32_compute(out, outPos) != read_be32(data, dataLen - 4)) return false;
    outLen = outPos;
    return true;
}

static bool write_chunk(uint8_t* out, size_t& pos, size_t cap, const char tag[4], const uint8_t* payload, size_t plen, const uint32_t crcTab[256]) {
    if (pos > cap || cap - pos < 12 + plen) return false;
    write_be32(out, pos, (uint32_t)plen);
    std::memcpy(out + pos + 4, tag, 4);
    if (plen) std::memcpy(out + pos + 8, payload, plen);
    uint32_t crc = crc32_update(0xFFFFFFFFu, out, pos + 4, 4 + plen, crcTab) ^ 0xFFFFFFFFu;
    write_be32(out, pos + 8 + plen, crc);
    pos += 12 + plen;
    return true;
}

static size_t png_encode_rgba(const uint8_t* rgba, int w, int h, uint8_t* filt, uint8_t* zbuf, int* hashHead,
                              uint8_t* out, size_t outCap, const uint32_t crcTab[256], const uint32_t litC[288], const int litL[288]) {
    filter_image_rgba(rgba, w, h, filt);
    size_t flen = ((size_t)w * 4 + 1) * (size_t)h;
    size_t zlen = zlib_deflate_fixed(filt, flen, zbuf, outCap, hashHead, litC, litL);
    if (!zlen) return 0;
    static const uint8_t sig[8] = {137,80,78,71,13,10,26,10};
    std::memcpy(out, sig, 8);
    size_t pos = 8;
    uint8_t ihdr[13] = {}; write_be32(ihdr, 0, (uint32_t)w); write_be32(ihdr, 4, (uint32_t)h); ihdr[8] = 8; ihdr[9] = 6;
    if (!write_chunk(out, pos, outCap, "IHDR", ihdr, 13, crcTab)) return 0;
    if (!write_chunk(out, pos, outCap, "IDAT", zbuf, zlen, crcTab)) return 0;
    if (!write_chunk(out, pos, outCap, "IEND", nullptr, 0, crcTab)) return 0;
    return pos;
}

static bool png_decode_rgba(const uint8_t* png, size_t pngLen, uint8_t* idat, size_t idatCap, uint8_t* filt, size_t filtCap,
                            uint8_t* out, size_t outCap, int& ow, int& oh, const uint32_t crcTab[256]) {
    static const uint8_t sig[8] = {137,80,78,71,13,10,26,10};
    if (pngLen < 33 || std::memcmp(png, sig, 8) != 0) return false;
    size_t pos = 8, idatLen = 0, expFilt = 0; bool seenH = false, seenE = false; int w = 0, h = 0;
    while (pos < pngLen) {
        if (pngLen - pos < 12) return false;
        size_t cl = read_be32(png, pos);
        if (cl > pngLen - pos - 12) return false;
        if ((crc32_update(0xFFFFFFFFu, png, pos + 4, 4 + cl, crcTab) ^ 0xFFFFFFFFu) != read_be32(png, pos + 8 + cl)) return false;
        const uint8_t* t = png + pos + 4; const uint8_t* d = png + pos + 8;
        if (std::memcmp(t, "IHDR", 4) == 0) {
            if (seenH || cl != 13) return false;
            uint32_t wu = read_be32(d, 0), hu = read_be32(d, 4);
            uint64_t px = (uint64_t)wu * hu;
            if (!wu || !hu || px > MAX_PIXELS || d[8] != 8 || d[9] != 6 || d[10] || d[11] || d[12]) return false;
            w = (int)wu; h = (int)hu; expFilt = ((size_t)w * 4 + 1) * (size_t)h;
            if (expFilt > filtCap || px * 4 > outCap) return false;
            seenH = true;
        } else if (std::memcmp(t, "IDAT", 4) == 0) {
            if (!seenH || cl > idatCap - idatLen) return false;
            std::memcpy(idat + idatLen, d, cl); idatLen += cl;
        } else if (std::memcmp(t, "IEND", 4) == 0) {
            if (!seenH || cl != 0) return false;
            seenE = true; break;
        } else if (!seenH) return false;
        pos += 12 + cl;
    }
    if (!seenH || !seenE || !idatLen) return false;
    size_t got = 0;
    if (!zlib_inflate(idat, idatLen, filt, expFilt, got) || got != expFilt) return false;
    if (!unfilter_image_rgba(filt, w, h, out)) return false;
    ow = w; oh = h;
    return true;
}

int main() {
    const int W = 512, H = 512, reps = 5;
    size_t pxLen = (size_t)W * H * 4, filtLen = ((size_t)W * 4 + 1) * H, maxComp = filtLen + filtLen / 4 + 65536;
    uint32_t crcTab[256]; init_crc32_table(crcTab);
    uint32_t litC[288]; int litL[288];
    for (int s = 0; s <= 143; ++s) { litC[s] = reverse_bits((uint32_t)(48 + s), 8); litL[s] = 8; }
    for (int s = 144; s <= 255; ++s) { litC[s] = reverse_bits((uint32_t)(400 + s - 144), 9); litL[s] = 9; }
    for (int s = 256; s <= 279; ++s) { litC[s] = reverse_bits((uint32_t)(s - 256), 7); litL[s] = 7; }
    for (int s = 280; s <= 287; ++s) { litC[s] = reverse_bits((uint32_t)(192 + s - 280), 8); litL[s] = 8; }

    std::vector<uint8_t> src(pxLen), filt(filtLen), zbuf(maxComp), png(maxComp), idat(maxComp), decF(filtLen), dec(pxLen);
    std::vector<int> hashHead(LZ_HASH_SIZE);
    for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) {
        size_t o = ((size_t)y * W + x) * 4;
        if ((x & 31) < 12 && (y & 31) < 12) { src[o] = 40; src[o+1] = 120; src[o+2] = 200; src[o+3] = 255; }
        else { src[o] = (uint8_t)(x + y); src[o+1] = (uint8_t)(x * 3); src[o+2] = (uint8_t)(y * 5); src[o+3] = ((x ^ y) & 15) == 0 ? 180 : 255; }
    }

    size_t pngLen = 0;
    auto t0 = std::chrono::steady_clock::now();
    for (int r = 0; r < reps; ++r) pngLen = png_encode_rgba(src.data(), W, H, filt.data(), zbuf.data(), hashHead.data(), png.data(), maxComp, crcTab, litC, litL);
    auto t1 = std::chrono::steady_clock::now();
    if (!pngLen) return 1;

    int ow = 0, oh = 0; bool ok = false;
    auto t2 = std::chrono::steady_clock::now();
    for (int r = 0; r < reps; ++r) ok = png_decode_rgba(png.data(), pngLen, idat.data(), maxComp, decF.data(), filtLen, dec.data(), pxLen, ow, oh, crcTab);
    auto t3 = std::chrono::steady_clock::now();
    if (!ok || ow != W || oh != H || std::memcmp(src.data(), dec.data(), pxLen) != 0) return 2;

    double encMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    double decMs = std::chrono::duration<double, std::milli>(t3 - t2).count();
    double rawMB = ((double)pxLen * reps) / (1024.0 * 1024.0);
    std::printf("cpp20_png: enc_bytes=%zu enc_hash=%016llx enc_ms=%.4f enc_MBs=%.3f dec_ms=%.4f dec_MBs=%.3f\n",
                pngLen, (unsigned long long)fnv1a(png.data(), pngLen), encMs, rawMB / (encMs / 1000.0), decMs, rawMB / (decMs / 1000.0));
    return 0;
}

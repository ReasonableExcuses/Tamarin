// Fair apples-to-apples safe Rust baseline for tamarin_png (0 unsafe).
use std::time::Instant;

const MAX_PIXELS: u64 = 16_777_216;
const MAX_HUFF_BITS: usize = 15;
const MAX_LCODES: usize = 286;
const MAX_DCODES: usize = 30;
const LZ_HASH_SIZE: usize = 32768;
const LZ_HASH_MASK: usize = 32767;
const LZ_WINDOW: usize = 32768;

const LEN_BASE: [usize; 29] = [3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258];
const LEN_EXTRA: [u32; 29] = [0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0];
const DIST_BASE: [usize; 30] = [1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577];
const DIST_EXTRA: [u32; 30] = [0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13];

fn init_crc32_table() -> [u32; 256] {
    let mut tab = [0u32; 256];
    for n in 0..256 {
        let mut c = n as u32;
        for _ in 0..8 { c = if c & 1 != 0 { 0xEDB8_8320 ^ (c >> 1) } else { c >> 1 }; }
        tab[n] = c;
    }
    tab
}
fn crc32_update(mut c: u32, data: &[u8], tab: &[u32; 256]) -> u32 {
    for &b in data { c = tab[((c ^ b as u32) & 255) as usize] ^ (c >> 8); }
    c
}
fn adler32_compute(data: &[u8]) -> u32 {
    let (mut s1, mut s2) = (1u32, 0u32);
    for chunk in data.chunks(5552) {
        for &b in chunk { s1 += b as u32; s2 += s1; }
        s1 %= 65521; s2 %= 65521;
    }
    (s2 << 16) | s1
}
fn fnv1a(data: &[u8]) -> u64 {
    let mut h = 14695981039346656037u64;
    for &b in data { h ^= b as u64; h = h.wrapping_mul(1099511628211); }
    h
}
fn read_be32(b: &[u8], o: usize) -> u32 {
    u32::from_be_bytes([b[o], b[o + 1], b[o + 2], b[o + 3]])
}
fn write_be32(b: &mut [u8], o: usize, v: u32) {
    b[o..o + 4].copy_from_slice(&v.to_be_bytes());
}
fn paeth(a: i32, b: i32, c: i32) -> u8 {
    let pa = (b - c).abs();
    let pb = (a - c).abs();
    let pc = ((b - c) + (a - c)).abs();
    if pa <= pb && pa <= pc { a as u8 } else if pb <= pc { b as u8 } else { c as u8 }
}
fn filter_rgba(rgba: &[u8], w: usize, h: usize, filt: &mut [u8]) {
    let stride = w * 4;
    let out_row = stride + 1;
    for y in 0..h {
        let sb = y * stride;
        let db = y * out_row;
        let ft = if y > 0 { 4u8 } else { 1u8 };
        filt[db] = ft;
        if ft == 1 {
            for x in 0..stride {
                let l = if x >= 4 { rgba[sb + x - 4] } else { 0 };
                filt[db + 1 + x] = rgba[sb + x].wrapping_sub(l);
            }
        } else {
            let pb = sb - stride;
            for x in 0..4 {
                filt[db + 1 + x] = rgba[sb + x].wrapping_sub(paeth(0, rgba[pb + x] as i32, 0));
            }
            for x in 4..stride {
                let l = rgba[sb + x - 4] as i32;
                let u = rgba[pb + x] as i32;
                let ul = rgba[pb + x - 4] as i32;
                filt[db + 1 + x] = rgba[sb + x].wrapping_sub(paeth(l, u, ul));
            }
        }
    }
}
fn unfilter_rgba(filt: &[u8], w: usize, h: usize, out: &mut [u8]) -> bool {
    let stride = w * 4;
    let in_row = stride + 1;
    for y in 0..h {
        let sb = y * in_row;
        let db = y * stride;
        match filt[sb] {
            0 => out[db..db + stride].copy_from_slice(&filt[sb + 1..sb + 1 + stride]),
            1 => for x in 0..stride {
                let l = if x >= 4 { out[db + x - 4] } else { 0 };
                out[db + x] = filt[sb + 1 + x].wrapping_add(l);
            },
            2 => for x in 0..stride {
                let u = if y > 0 { out[db - stride + x] } else { 0 };
                out[db + x] = filt[sb + 1 + x].wrapping_add(u);
            },
            3 => for x in 0..stride {
                let l = if x >= 4 { out[db + x - 4] as i32 } else { 0 };
                let u = if y > 0 { out[db - stride + x] as i32 } else { 0 };
                out[db + x] = filt[sb + 1 + x].wrapping_add(((l + u) >> 1) as u8);
            },
            4 => {
                if y == 0 {
                    let (mut lr, mut lg, mut lb, mut la) = (0u8, 0u8, 0u8, 0u8);
                    let mut x = 0usize;
                    while x < stride {
                        let (s, d) = (sb + 1 + x, db + x);
                        lr = filt[s].wrapping_add(lr); lg = filt[s + 1].wrapping_add(lg);
                        lb = filt[s + 2].wrapping_add(lb); la = filt[s + 3].wrapping_add(la);
                        out[d] = lr; out[d + 1] = lg; out[d + 2] = lb; out[d + 3] = la;
                        x += 4;
                    }
                } else {
                    let (mut lr, mut lg, mut lb, mut la) = (0i32, 0i32, 0i32, 0i32);
                    let (mut ulr, mut ulg, mut ulb, mut ula) = (0i32, 0i32, 0i32, 0i32);
                    let pb = db - stride;
                    let mut x = 0usize;
                    while x < stride {
                        let (s, p, d) = (sb + 1 + x, pb + x, db + x);
                        let (ur, ug, ub, ua) = (out[p] as i32, out[p + 1] as i32, out[p + 2] as i32, out[p + 3] as i32);
                        let nr = filt[s].wrapping_add(paeth(lr, ur, ulr));
                        let ng = filt[s + 1].wrapping_add(paeth(lg, ug, ulg));
                        let nb = filt[s + 2].wrapping_add(paeth(lb, ub, ulb));
                        let na = filt[s + 3].wrapping_add(paeth(la, ua, ula));
                        out[d] = nr; out[d + 1] = ng; out[d + 2] = nb; out[d + 3] = na;
                        lr = nr as i32; lg = ng as i32; lb = nb as i32; la = na as i32;
                        ulr = ur; ulg = ug; ulb = ub; ula = ua;
                        x += 4;
                    }
                }
            },
            _ => return false,
        }
    }
    true
}
fn reverse_bits(mut v: u32, n: u32) -> u32 {
    let mut r = 0u32;
    for _ in 0..n { r = (r << 1) | (v & 1); v >>= 1; }
    r
}
struct BitWriter { buf: u64, cnt: u32, pos: usize, cap: usize, ovf: bool }
impl BitWriter {
    fn put(&mut self, out: &mut [u8], bits: u32, n: u32) {
        self.buf |= (bits as u64) << self.cnt;
        self.cnt += n;
        while self.cnt >= 8 {
            if self.pos >= self.cap { self.ovf = true; return; }
            out[self.pos] = self.buf as u8;
            self.pos += 1; self.buf >>= 8; self.cnt -= 8;
        }
    }
}
fn lz_hash3(s: &[u8], p: usize) -> usize {
    let h = (((s[p] as u32) << 10) ^ ((s[p + 1] as u32) << 5) ^ s[p + 2] as u32).wrapping_mul(2654435761);
    ((h >> 17) as usize) & LZ_HASH_MASK
}
fn zlib_deflate_fixed(src: &[u8], out: &mut [u8], hh: &mut [i32], lit_c: &[u32; 288], lit_l: &[u32; 288]) -> usize {
    if out.len() < 8 { return 0; }
    out[0] = 120; out[1] = 156;
    hh.fill(-1);
    let mut bw = BitWriter { buf: 0, cnt: 0, pos: 2, cap: out.len() - 4, ovf: false };
    bw.put(out, 3, 3);
    let mut pos = 0usize;
    while pos < src.len() {
        let (mut best_len, mut best_dist) = (0usize, 0usize);
        if src.len() - pos >= 3 {
            let h = lz_hash3(src, pos);
            let cand = hh[h];
            hh[h] = pos as i32;
            if cand >= 0 {
                let cpos = cand as usize;
                let dist = pos - cpos;
                if dist > 0 && dist <= LZ_WINDOW {
                    let max_len = (src.len() - pos).min(258);
                    let mut ml = 0usize;
                    while ml < max_len && src[cpos + ml] == src[pos + ml] { ml += 1; }
                    if ml >= 3 { best_len = ml; best_dist = dist; }
                }
            }
        }
        if best_len >= 3 {
            let mut lsym = 0;
            for i in 0..29 {
                let hi = if i == 28 { 258 } else { LEN_BASE[i + 1] - 1 };
                if best_len >= LEN_BASE[i] && best_len <= hi { lsym = i; break; }
            }
            bw.put(out, lit_c[257 + lsym], lit_l[257 + lsym]);
            if LEN_EXTRA[lsym] > 0 { bw.put(out, (best_len - LEN_BASE[lsym]) as u32, LEN_EXTRA[lsym]); }
            let mut dsym = 0;
            for i in 0..30 {
                let hi = if i == 29 { 32768 } else { DIST_BASE[i + 1] - 1 };
                if best_dist >= DIST_BASE[i] && best_dist <= hi { dsym = i; break; }
            }
            bw.put(out, reverse_bits(dsym as u32, 5), 5);
            if DIST_EXTRA[dsym] > 0 { bw.put(out, (best_dist - DIST_BASE[dsym]) as u32, DIST_EXTRA[dsym]); }
            pos += best_len;
        } else {
            let s = src[pos] as usize;
            bw.put(out, lit_c[s], lit_l[s]);
            pos += 1;
        }
        if bw.ovf { return 0; }
    }
    bw.put(out, lit_c[256], lit_l[256]);
    if bw.cnt > 0 { if bw.pos >= bw.cap { return 0; } out[bw.pos] = bw.buf as u8; bw.pos += 1; }
    write_be32(out, bw.pos, adler32_compute(src));
    bw.pos + 4
}
struct BitReader { buf: u64, cnt: u32, pos: usize, end: usize }
impl BitReader {
    fn read(&mut self, data: &[u8], n: u32) -> Option<u32> {
        if n == 0 { return Some(0); }
        while self.cnt < n {
            if self.pos >= self.end { return None; }
            self.buf |= (data[self.pos] as u64) << self.cnt;
            self.pos += 1; self.cnt += 8;
        }
        let v = (self.buf & ((1u64 << n) - 1)) as u32;
        self.buf >>= n; self.cnt -= n;
        Some(v)
    }
}
struct HuffTable { count: [i32; 16], sym: [i32; 288] }
impl HuffTable {
    fn build(lens: &[i32]) -> Option<Self> {
        let mut ht = HuffTable { count: [0; 16], sym: [0; 288] };
        for &l in lens { if l < 0 || l as usize > MAX_HUFF_BITS { return None; } ht.count[l as usize] += 1; }
        if ht.count[0] == lens.len() as i32 { return Some(ht); }
        let mut left = 1i32;
        for l in 1..=MAX_HUFF_BITS { left = (left << 1) - ht.count[l]; if left < 0 { return None; } }
        let mut offs = [0usize; 16];
        for l in 1..MAX_HUFF_BITS { offs[l + 1] = offs[l] + ht.count[l] as usize; }
        for (s, &l) in lens.iter().enumerate() {
            if l != 0 { ht.sym[offs[l as usize]] = s as i32; offs[l as usize] += 1; }
        }
        Some(ht)
    }
    fn decode(&self, br: &mut BitReader, data: &[u8]) -> Option<usize> {
        let (mut code, mut first, mut idx) = (0i32, 0i32, 0usize);
        let (mut bbuf, mut bcnt, mut bpos, end) = (br.buf, br.cnt, br.pos, br.end);
        for l in 1..=MAX_HUFF_BITS {
            if bcnt == 0 {
                if bpos >= end { br.buf = bbuf; br.cnt = bcnt; br.pos = bpos; return None; }
                bbuf = data[bpos] as u64;
                bpos += 1;
                bcnt = 8;
            }
            code |= (bbuf & 1) as i32;
            bbuf >>= 1;
            bcnt -= 1;
            let c = self.count[l];
            if code - c < first {
                br.buf = bbuf; br.cnt = bcnt; br.pos = bpos;
                return Some(self.sym[idx + (code - first) as usize] as usize);
            }
            idx += c as usize; first = (first + c) << 1; code <<= 1;
        }
        br.buf = bbuf; br.cnt = bcnt; br.pos = bpos;
        None
    }
}
fn inflate_codes(br: &mut BitReader, data: &[u8], lt: &HuffTable, dt: &HuffTable, out: &mut [u8], out_pos: &mut usize) -> bool {
    let mut op = *out_pos;
    loop {
        let sym = match lt.decode(br, data) { Some(s) if s <= 285 => s, _ => { *out_pos = op; return false; } };
        if sym < 256 {
            if op >= out.len() { *out_pos = op; return false; }
            out[op] = sym as u8; op += 1;
        } else if sym == 256 { *out_pos = op; return true; }
        else {
            let li = sym - 257;
            let ex = match br.read(data, LEN_EXTRA[li]) { Some(v) => v as usize, None => { *out_pos = op; return false; } };
            let ml = LEN_BASE[li] + ex;
            let ds = match dt.decode(br, data) { Some(s) if s < 30 => s, _ => { *out_pos = op; return false; } };
            let dex = match br.read(data, DIST_EXTRA[ds]) { Some(v) => v as usize, None => { *out_pos = op; return false; } };
            let dist = DIST_BASE[ds] + dex;
            if dist == 0 || dist > op || ml > out.len() - op { *out_pos = op; return false; }
            let src_off = op - dist;
            for k in 0..ml { out[op + k] = out[src_off + k]; }
            op += ml;
        }
    }
}
fn zlib_inflate(data: &[u8], out: &mut [u8]) -> Option<usize> {
    if data.len() < 6 { return None; }
    let (cmf, flg) = (data[0], data[1]);
    if (cmf & 15) != 8 || (cmf >> 4) > 7 || (((cmf as u32) << 8) + flg as u32) % 31 != 0 || (flg & 32) != 0 { return None; }
    let mut br = BitReader { buf: 0, cnt: 0, pos: 2, end: data.len() - 4 };
    let (mut op, mut bfinal) = (0usize, 0u32);
    while bfinal == 0 {
        bfinal = br.read(data, 1)?;
        match br.read(data, 2)? {
            0 => {
                let drop = br.cnt & 7; if drop > 0 { br.buf >>= drop; br.cnt -= drop; }
                let mut h = [0u8; 4];
                for b in &mut h { *b = br.read(data, 8)? as u8; }
                let sl = u16::from_le_bytes([h[0], h[1]]) as usize;
                let nl = u16::from_le_bytes([h[2], h[3]]) as usize;
                if (sl ^ nl) != 65535 || sl > out.len() - op { return None; }
                for _ in 0..sl { out[op] = br.read(data, 8)? as u8; op += 1; }
            }
            1 => {
                let mut ll = [8i32; 288];
                ll[144..256].fill(9); ll[256..280].fill(7);
                let dl = [5i32; 32];
                let lt = HuffTable::build(&ll)?; let dt = HuffTable::build(&dl)?;
                if !inflate_codes(&mut br, data, &lt, &dt, out, &mut op) { return None; }
            }
            2 => {
                let nl = br.read(data, 5)? as usize + 257;
                let nd = br.read(data, 5)? as usize + 1;
                let nc = br.read(data, 4)? as usize + 4;
                if nl > MAX_LCODES || nd > MAX_DCODES { return None; }
                const ORD: [usize; 19] = [16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15];
                let mut cl = [0i32; 19];
                for i in 0..nc { cl[ORD[i]] = br.read(data, 3)? as i32; }
                let ct = HuffTable::build(&cl)?;
                let mut lens = [0i32; 316];
                let (mut idx, tot) = (0usize, nl + nd);
                while idx < tot {
                    let s = ct.decode(&mut br, data)?;
                    if s < 16 { lens[idx] = s as i32; idx += 1; }
                    else {
                        let (rv, rc) = match s {
                            16 => { if idx == 0 { return None; } (lens[idx - 1], 3 + br.read(data, 2)? as usize) }
                            17 => (0, 3 + br.read(data, 3)? as usize),
                            _ => (0, 11 + br.read(data, 7)? as usize),
                        };
                        if idx + rc > tot { return None; }
                        lens[idx..idx + rc].fill(rv); idx += rc;
                    }
                }
                if lens[256] == 0 { return None; }
                let lt = HuffTable::build(&lens[..nl])?; let dt = HuffTable::build(&lens[nl..nl + nd])?;
                if !inflate_codes(&mut br, data, &lt, &dt, out, &mut op) { return None; }
            }
            _ => return None,
        }
    }
    if adler32_compute(&out[..op]) != read_be32(data, data.len() - 4) { return None; }
    Some(op)
}
fn write_chunk(out: &mut [u8], pos: &mut usize, tag: &[u8; 4], payload: &[u8], crc_tab: &[u32; 256]) -> bool {
    if out.len().saturating_sub(*pos) < 12 + payload.len() { return false; }
    write_be32(out, *pos, payload.len() as u32);
    out[*pos + 4..*pos + 8].copy_from_slice(tag);
    out[*pos + 8..*pos + 8 + payload.len()].copy_from_slice(payload);
    let crc = crc32_update(0xFFFF_FFFF, &out[*pos + 4..*pos + 8 + payload.len()], crc_tab) ^ 0xFFFF_FFFF;
    write_be32(out, *pos + 8 + payload.len(), crc);
    *pos += 12 + payload.len();
    true
}
fn png_encode_rgba(rgba: &[u8], w: usize, h: usize, filt: &mut [u8], zbuf: &mut [u8], hh: &mut [i32],
                   out: &mut [u8], crc_tab: &[u32; 256], lit_c: &[u32; 288], lit_l: &[u32; 288]) -> usize {
    filter_rgba(rgba, w, h, filt);
    let zlen = zlib_deflate_fixed(filt, zbuf, hh, lit_c, lit_l);
    if zlen == 0 { return 0; }
    out[..8].copy_from_slice(&[137,80,78,71,13,10,26,10]);
    let mut pos = 8usize;
    let mut ihdr = [0u8; 13];
    write_be32(&mut ihdr, 0, w as u32); write_be32(&mut ihdr, 4, h as u32); ihdr[8] = 8; ihdr[9] = 6;
    if !write_chunk(out, &mut pos, b"IHDR", &ihdr, crc_tab) { return 0; }
    if !write_chunk(out, &mut pos, b"IDAT", &zbuf[..zlen], crc_tab) { return 0; }
    if !write_chunk(out, &mut pos, b"IEND", &[], crc_tab) { return 0; }
    pos
}
fn png_decode_rgba(png: &[u8], idat: &mut [u8], filt: &mut [u8], out: &mut [u8], crc_tab: &[u32; 256]) -> Option<(usize, usize)> {
    if png.len() < 33 || &png[..8] != &[137,80,78,71,13,10,26,10] { return None; }
    let (mut pos, mut idat_len, mut exp_filt, mut seen_h, mut seen_e, mut w, mut h) = (8usize, 0usize, 0usize, false, false, 0usize, 0usize);
    while pos < png.len() {
        if png.len() - pos < 12 { return None; }
        let cl = read_be32(png, pos) as usize;
        if cl > png.len() - pos - 12 { return None; }
        if (crc32_update(0xFFFF_FFFF, &png[pos + 4..pos + 8 + cl], crc_tab) ^ 0xFFFF_FFFF) != read_be32(png, pos + 8 + cl) { return None; }
        let t = &png[pos + 4..pos + 8]; let d = &png[pos + 8..pos + 8 + cl];
        if t == b"IHDR" {
            if seen_h || cl != 13 { return None; }
            let (wu, hu) = (read_be32(d, 0) as u64, read_be32(d, 4) as u64);
            let px = wu.checked_mul(hu)?;
            if wu == 0 || hu == 0 || px > MAX_PIXELS || d[8] != 8 || d[9] != 6 || d[10] != 0 || d[11] != 0 || d[12] != 0 { return None; }
            w = wu as usize; h = hu as usize; exp_filt = (w * 4 + 1) * h;
            if exp_filt > filt.len() || (px as usize) * 4 > out.len() { return None; }
            seen_h = true;
        } else if t == b"IDAT" {
            if !seen_h || cl > idat.len() - idat_len { return None; }
            idat[idat_len..idat_len + cl].copy_from_slice(d); idat_len += cl;
        } else if t == b"IEND" {
            if !seen_h || cl != 0 { return None; }
            seen_e = true; break;
        } else if !seen_h { return None; }
        pos += 12 + cl;
    }
    if !seen_h || !seen_e || idat_len == 0 { return None; }
    let got = zlib_inflate(&idat[..idat_len], &mut filt[..exp_filt])?;
    if got != exp_filt || !unfilter_rgba(&filt[..exp_filt], w, h, out) { return None; }
    Some((w, h))
}
fn main() {
    let (w, h, reps) = (512usize, 512usize, 5usize);
    let px_len = w * h * 4;
    let filt_len = (w * 4 + 1) * h;
    let max_comp = filt_len + filt_len / 4 + 65536;
    let crc_tab = init_crc32_table();
    let (mut lit_c, mut lit_l) = ([0u32; 288], [0u32; 288]);
    for s in 0..=143 { lit_c[s] = reverse_bits(48 + s as u32, 8); lit_l[s] = 8; }
    for s in 144..=255 { lit_c[s] = reverse_bits(400 + (s - 144) as u32, 9); lit_l[s] = 9; }
    for s in 256..=279 { lit_c[s] = reverse_bits((s - 256) as u32, 7); lit_l[s] = 7; }
    for s in 280..=287 { lit_c[s] = reverse_bits(192 + (s - 280) as u32, 8); lit_l[s] = 8; }

    let (mut src, mut filt, mut zbuf, mut png, mut idat, mut dec_f, mut dec) =
        (vec![0u8; px_len], vec![0u8; filt_len], vec![0u8; max_comp], vec![0u8; max_comp], vec![0u8; max_comp], vec![0u8; filt_len], vec![0u8; px_len]);
    let mut hh = vec![-1i32; LZ_HASH_SIZE];
    for y in 0..h { for x in 0..w {
        let o = (y * w + x) * 4;
        if (x & 31) < 12 && (y & 31) < 12 { src[o..o+4].copy_from_slice(&[40,120,200,255]); }
        else { src[o] = (x + y) as u8; src[o+1] = (x * 3) as u8; src[o+2] = (y * 5) as u8; src[o+3] = if ((x ^ y) & 15) == 0 { 180 } else { 255 }; }
    }}

    let mut png_len = 0usize;
    let t0 = Instant::now();
    for _ in 0..reps { png_len = png_encode_rgba(&src, w, h, &mut filt, &mut zbuf, &mut hh, &mut png, &crc_tab, &lit_c, &lit_l); }
    let enc_ms = t0.elapsed().as_secs_f64() * 1000.0;
    assert!(png_len > 0);

    let mut ok = None;
    let t1 = Instant::now();
    for _ in 0..reps { ok = png_decode_rgba(&png[..png_len], &mut idat, &mut dec_f, &mut dec, &crc_tab); }
    let dec_ms = t1.elapsed().as_secs_f64() * 1000.0;
    assert!(ok == Some((w, h)) && dec == src);

    let raw_mb = (px_len * reps) as f64 / (1024.0 * 1024.0);
    println!("rust_png: enc_bytes={} enc_hash={:016x} enc_ms={:.4} enc_MBs={:.3} dec_ms={:.4} dec_MBs={:.3}",
             png_len, fnv1a(&png[..png_len]), enc_ms, raw_mb / (enc_ms / 1000.0), dec_ms, raw_mb / (dec_ms / 1000.0));
}

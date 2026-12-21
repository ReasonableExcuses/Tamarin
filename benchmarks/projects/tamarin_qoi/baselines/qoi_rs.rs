use std::time::Instant;

#[inline]
fn pack_rgba(r: u8, g: u8, b: u8, a: u8) -> u32 {
    (r as u32) | ((g as u32) << 8) | ((b as u32) << 16) | ((a as u32) << 24)
}
#[inline]
fn qoi_hash(r: u8, g: u8, b: u8, a: u8) -> usize {
    ((r as u32 * 3 + g as u32 * 5 + b as u32 * 7 + a as u32 * 11) & 63) as usize
}

fn qoi_encode(pixels: &[u8], width: usize, height: usize, out_buf: &mut [u8]) -> Option<usize> {
    let px_len = width.checked_mul(height)?.checked_mul(4)?;
    if px_len > pixels.len() || out_buf.len() < 22 { return None; }
    out_buf[0..4].copy_from_slice(b"qoif");
    out_buf[4..8].copy_from_slice(&(width as u32).to_be_bytes());
    out_buf[8..12].copy_from_slice(&(height as u32).to_be_bytes());
    out_buf[12] = 4;
    out_buf[13] = 0;

    let mut index = [0u32; 64];
    let (mut pr, mut pg, mut pb, mut pa) = (0u8, 0u8, 0u8, 255u8);
    let mut prev_px = pack_rgba(pr, pg, pb, pa);
    let mut run = 0u8;
    let mut p = 14usize;
    let max_p = out_buf.len() - 8;
    let last_off = px_len - 4;

    let mut off = 0usize;
    while off < px_len {
        if p + 5 > max_p { return None; }
        let r = pixels[off];
        let g = pixels[off + 1];
        let b = pixels[off + 2];
        let a = pixels[off + 3];
        let cur_px = pack_rgba(r, g, b, a);
        if cur_px == prev_px {
            run += 1;
            if run == 62 || off == last_off {
                out_buf[p] = 192 + (run - 1);
                p += 1;
                run = 0;
            }
        } else {
            if run > 0 {
                out_buf[p] = 192 + (run - 1);
                p += 1;
                run = 0;
            }
            let idx = qoi_hash(r, g, b, a);
            if index[idx] == cur_px {
                out_buf[p] = idx as u8;
                p += 1;
            } else {
                index[idx] = cur_px;
                if a == pa {
                    let vr = r as i32 - pr as i32;
                    let vg = g as i32 - pg as i32;
                    let vb = b as i32 - pb as i32;
                    let vgr = vr - vg;
                    let vgb = vb - vg;
                    if vr > -3 && vr < 2 && vg > -3 && vg < 2 && vb > -3 && vb < 2 {
                        out_buf[p] = (64 | ((vr + 2) << 4) | ((vg + 2) << 2) | (vb + 2)) as u8;
                        p += 1;
                    } else if vgr > -9 && vgr < 8 && vg > -33 && vg < 32 && vgb > -9 && vgb < 8 {
                        out_buf[p] = (128 | (vg + 32)) as u8;
                        out_buf[p + 1] = (((vgr + 8) << 4) | (vgb + 8)) as u8;
                        p += 2;
                    } else {
                        out_buf[p] = 254; out_buf[p + 1] = r; out_buf[p + 2] = g; out_buf[p + 3] = b;
                        p += 4;
                    }
                } else {
                    out_buf[p] = 255; out_buf[p + 1] = r; out_buf[p + 2] = g; out_buf[p + 3] = b; out_buf[p + 4] = a;
                    p += 5;
                }
            }
            pr = r; pg = g; pb = b; pa = a; prev_px = cur_px;
        }
        off += 4;
    }
    out_buf[p..p + 7].fill(0);
    out_buf[p + 7] = 1;
    Some(p + 8)
}

fn qoi_decode(data: &[u8], out_px: &mut [u8]) -> Option<(usize, usize, usize)> {
    if data.len() < 22 || &data[0..4] != b"qoif" { return None; }
    let w = u32::from_be_bytes([data[4], data[5], data[6], data[7]]) as usize;
    let h = u32::from_be_bytes([data[8], data[9], data[10], data[11]]) as usize;
    let (ch, cs) = (data[12], data[13]);
    if w == 0 || h == 0 || (ch != 3 && ch != 4) || cs > 1 { return None; }
    let pixels_total = w.checked_mul(h)?;
    if pixels_total == 0 || pixels_total > 67_108_864 { return None; }
    let px_len = pixels_total.checked_mul(4)?;
    if px_len > out_px.len() { return None; }
    let end_off = data.len() - 8;
    if &data[end_off..data.len()] != [0, 0, 0, 0, 0, 0, 0, 1] { return None; }

    let mut index = [0u32; 64];
    let (mut r, mut g, mut b, mut a) = (0u8, 0u8, 0u8, 255u8);
    let mut run = 0usize;
    let mut p = 14usize;
    let mut off = 0usize;
    while off < px_len {
        if run > 0 {
            run -= 1;
        } else if p < end_off {
            let b1 = data[p];
            p += 1;
            if b1 == 254 {
                if p + 3 > end_off { return None; }
                r = data[p]; g = data[p + 1]; b = data[p + 2];
                p += 3;
            } else if b1 == 255 {
                if p + 4 > end_off { return None; }
                r = data[p]; g = data[p + 1]; b = data[p + 2]; a = data[p + 3];
                p += 4;
            } else {
                match b1 & 192 {
                    0 => {
                        let px = index[b1 as usize];
                        r = px as u8; g = (px >> 8) as u8; b = (px >> 16) as u8; a = (px >> 24) as u8;
                    }
                    64 => {
                        r = r.wrapping_add(((b1 >> 4) & 3).wrapping_sub(2));
                        g = g.wrapping_add(((b1 >> 2) & 3).wrapping_sub(2));
                        b = b.wrapping_add((b1 & 3).wrapping_sub(2));
                    }
                    128 => {
                        if p + 1 > end_off { return None; }
                        let b2 = data[p];
                        p += 1;
                        let vg = (b1 & 63) as i32 - 32;
                        r = (r as i32 + vg - 8 + ((b2 >> 4) & 15) as i32) as u8;
                        g = (g as i32 + vg) as u8;
                        b = (b as i32 + vg - 8 + (b2 & 15) as i32) as u8;
                    }
                    _ => {
                        run = (b1 & 63) as usize;
                        if run == 62 || run == 63 { return None; }
                    }
                }
            }
            index[qoi_hash(r, g, b, a)] = pack_rgba(r, g, b, a);
        }
        out_px[off] = r; out_px[off + 1] = g; out_px[off + 2] = b; out_px[off + 3] = a;
        off += 4;
    }
    Some((px_len, w, h))
}

fn fnv1a(data: &[u8]) -> u64 {
    let mut h = 14695981039346656037u64;
    for &b in data { h ^= b as u64; h = h.wrapping_mul(1099511628211u64); }
    h
}

fn main() {
    const W: usize = 1024;
    const H: usize = 1024;
    const PX_LEN: usize = W * H * 4;
    const MAX_ENC: usize = PX_LEN + W * H + 32;
    const REPS: usize = 10;

    let mut src = vec![0u8; PX_LEN];
    let mut enc = vec![0u8; MAX_ENC];
    let mut dec = vec![0u8; PX_LEN];
    for y in 0..H {
        for x in 0..W {
            let off = (y * W + x) * 4;
            if (x & 31) < 12 && (y & 31) < 12 {
                src[off] = 40; src[off + 1] = 120; src[off + 2] = 200; src[off + 3] = 255;
            } else {
                src[off] = ((x + y) & 255) as u8;
                src[off + 1] = ((x * 3) & 255) as u8;
                src[off + 2] = ((y * 5) & 255) as u8;
                src[off + 3] = if ((x ^ y) & 15) == 0 { 180 } else { 255 };
            }
        }
    }

    let mut enc_len = 0usize;
    let t0 = Instant::now();
    for _ in 0..REPS {
        enc_len = qoi_encode(&src, W, H, &mut enc).unwrap();
    }
    let enc_ms = t0.elapsed().as_secs_f64() * 1000.0;

    let t1 = Instant::now();
    for _ in 0..REPS {
        let (dl, _, _) = qoi_decode(&enc[..enc_len], &mut dec).unwrap();
        assert_eq!(dl, PX_LEN);
    }
    let dec_ms = t1.elapsed().as_secs_f64() * 1000.0;
    assert_eq!(src, dec);

    let raw_mb = (PX_LEN * REPS) as f64 / (1024.0 * 1024.0);
    println!(
        "rust_qoi: enc_bytes={} enc_hash={:x} enc_ms={:.4} enc_MBs={:.2} dec_ms={:.4} dec_MBs={:.2}",
        enc_len, fnv1a(&enc[..enc_len]),
        enc_ms, raw_mb / (enc_ms / 1000.0), dec_ms, raw_mb / (dec_ms / 1000.0)
    );
}

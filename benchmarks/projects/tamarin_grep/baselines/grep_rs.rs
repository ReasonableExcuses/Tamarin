use std::env;
use std::fs::{self, File};
use std::io::Read;
use std::path::{Path, PathBuf};
use std::time::Instant;

#[inline]
fn ascii_lower(b: u8) -> u8 {
    if (b'A'..=b'Z').contains(&b) { b + 32 } else { b }
}

fn should_skip_dir(name: &str) -> bool {
    matches!(name, ".git" | "build" | "node_modules" | "target" | ".vs" | "__pycache__")
}

fn is_binary_prefix(buf: &[u8]) -> bool {
    let limit = buf.len().min(1024);
    buf[..limit].contains(&0)
}

fn build_skip_table(pat: &[u8], ignore_case: bool) -> [usize; 256] {
    let mut skip = [pat.len(); 256];
    let last = pat.len() - 1;
    for i in 0..last {
        let shift = last - i;
        let ch = pat[i];
        if ignore_case {
            let lo = ascii_lower(ch);
            skip[lo as usize] = shift;
            if (b'a'..=b'z').contains(&lo) {
                skip[(lo - 32) as usize] = shift;
            }
        } else {
            skip[ch as usize] = shift;
        }
    }
    skip
}

fn horspool_find(buf: &[u8], start: usize, pat: &[u8], skip: &[usize; 256], ignore_case: bool) -> Option<usize> {
    let pat_len = pat.len();
    if pat_len == 0 || buf.len().saturating_sub(start) < pat_len {
        return None;
    }
    let last = pat_len - 1;
    let max_pos = buf.len() - pat_len;
    let mut pos = start;
    if !ignore_case {
        let last_byte = pat[last];
        while pos <= max_pos {
            let c = buf[pos + last];
            if c == last_byte {
                let mut j = last;
                let mut matched = true;
                while j > 0 {
                    j -= 1;
                    if buf[pos + j] != pat[j] {
                        matched = false;
                        break;
                    }
                }
                if matched {
                    return Some(pos);
                }
            }
            pos += skip[c as usize];
        }
        return None;
    }
    let last_lo = ascii_lower(pat[last]);
    while pos <= max_pos {
        let c = buf[pos + last];
        if ascii_lower(c) == last_lo {
            let mut j = last;
            let mut matched = true;
            while j > 0 {
                j -= 1;
                if ascii_lower(buf[pos + j]) != ascii_lower(pat[j]) {
                    matched = false;
                    break;
                }
            }
            if matched {
                return Some(pos);
            }
        }
        pos += skip[c as usize];
    }
    None
}

fn count_newlines(buf: &[u8], from: usize, to: usize) -> i64 {
    let mut c = 0i64;
    for &b in &buf[from..to] {
        if b == b'\n' {
            c += 1;
        }
    }
    c
}

#[allow(clippy::too_many_arguments)]
fn search_file(
    p: &Path,
    pat: &[u8],
    skip: &[usize; 256],
    ignore_case: bool,
    bench_mode: bool,
    count_only: bool,
    total_files: &mut i64,
    total_bytes: &mut i64,
    total_matches: &mut i64,
    line_sum: &mut i64,
    scratch: &mut Vec<u8>,
) {
    let meta = match fs::metadata(p) {
        Ok(m) => m,
        Err(_) => return,
    };
    let fsz = meta.len();
    if fsz == 0 || fsz > 16_777_216 {
        return;
    }
    let need = fsz as usize;
    if scratch.len() < need {
        let mut cap = scratch.len().max(65536);
        while cap < need {
            cap *= 2;
        }
        scratch.resize(cap, 0);
    }
    let mut f = match File::open(p) {
        Ok(f) => f,
        Err(_) => return,
    };
    let n = match f.read(&mut scratch[..need]) {
        Ok(n) => n,
        Err(_) => return,
    };
    if n == 0 || is_binary_prefix(&scratch[..n]) {
        return;
    }
    *total_files += 1;
    *total_bytes += n as i64;

    let mut file_matches = 0i64;
    let mut pos = 0usize;
    let mut line_num = 1i64;
    let mut last_counted = 0usize;
    while pos + pat.len() <= n {
        let hit = match horspool_find(&scratch[..n], pos, pat, skip, ignore_case) {
            Some(h) => h,
            None => break,
        };
        line_num += count_newlines(&scratch[..n], last_counted, hit);
        last_counted = hit;
        file_matches += 1;
        *total_matches += 1;
        *line_sum += line_num;
        if !bench_mode && !count_only {
            println!("{}:{}", p.to_string_lossy(), line_num);
        }
        let mut nl = hit;
        while nl < n && scratch[nl] != b'\n' {
            nl += 1;
        }
        if nl >= n {
            break;
        }
        pos = nl + 1;
    }
    if !bench_mode && count_only && file_matches > 0 {
        println!("{}:{}", p.to_string_lossy(), file_matches);
    }
}

#[allow(clippy::too_many_arguments)]
fn walk_and_search(
    root: &Path,
    pat: &[u8],
    skip: &[usize; 256],
    ignore_case: bool,
    bench_mode: bool,
    count_only: bool,
    total_files: &mut i64,
    total_bytes: &mut i64,
    total_matches: &mut i64,
    line_sum: &mut i64,
    scratch: &mut Vec<u8>,
) {
    if root.is_file() {
        search_file(root, pat, skip, ignore_case, bench_mode, count_only,
                    total_files, total_bytes, total_matches, line_sum, scratch);
        return;
    }
    if !root.is_dir() {
        return;
    }
    let mut stack: Vec<PathBuf> = vec![root.to_path_buf()];
    while let Some(cur) = stack.pop() {
        let entries = match fs::read_dir(&cur) {
            Ok(e) => e,
            Err(_) => continue,
        };
        for entry in entries.flatten() {
            let path = entry.path();
            let ft = match entry.file_type() {
                Ok(t) => t,
                Err(_) => continue,
            };
            if ft.is_dir() {
                if let Some(name) = path.file_name().and_then(|s| s.to_str()) {
                    if !should_skip_dir(name) {
                        stack.push(path);
                    }
                }
            } else if ft.is_file() {
                search_file(&path, pat, skip, ignore_case, bench_mode, count_only,
                            total_files, total_bytes, total_matches, line_sum, scratch);
            }
        }
    }
}

fn main() {
    let args: Vec<String> = env::args().collect();
    let mut pat = String::new();
    let mut root = String::from(".");
    let mut ignore_case = false;
    let mut bench_mode = false;
    let mut count_only = false;
    let mut reps: i32 = 1;
    let mut pos_idx = 0;

    let mut i = 1;
    while i < args.len() {
        match args[i].as_str() {
            "-i" | "--ignore-case" => ignore_case = true,
            "--bench" => bench_mode = true,
            "-c" | "--count" => count_only = true,
            "--reps" if i + 1 < args.len() => {
                i += 1;
                if let Ok(v) = args[i].parse::<i32>() {
                    if v > 0 { reps = v; }
                }
            }
            a if pos_idx == 0 => { pat = a.to_string(); pos_idx += 1; }
            a if pos_idx == 1 => { root = a.to_string(); pos_idx += 1; }
            _ => {}
        }
        i += 1;
    }
    if pat.is_empty() {
        std::process::exit(1);
    }
    let pat_bytes = pat.as_bytes();
    let skip = build_skip_table(pat_bytes, ignore_case);
    let mut scratch = vec![0u8; 65536];

    let mut total_files = 0i64;
    let mut total_bytes = 0i64;
    let mut total_matches = 0i64;
    let mut line_sum = 0i64;

    let t0 = Instant::now();
    for _ in 0..reps {
        total_files = 0;
        total_bytes = 0;
        total_matches = 0;
        line_sum = 0;
        walk_and_search(Path::new(&root), pat_bytes, &skip, ignore_case, bench_mode, count_only,
                        &mut total_files, &mut total_bytes, &mut total_matches, &mut line_sum, &mut scratch);
    }
    let elapsed_ms = t0.elapsed().as_secs_f64() * 1000.0;

    if bench_mode {
        let total_mb = (total_bytes as f64 * reps as f64) / (1024.0 * 1024.0);
        let mb_per_sec = total_mb / (elapsed_ms / 1000.0);
        println!(
            "rust-grep: files={} bytes={} matches={} line_sum={} reps={} elapsed_ms={:.4} throughput_MBs={:.3}",
            total_files, total_bytes, total_matches, line_sum, reps, elapsed_ms, mb_per_sec
        );
    }
}

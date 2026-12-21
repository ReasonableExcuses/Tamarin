use std::sync::{
    atomic::{AtomicBool, Ordering},
    Arc, Barrier,
};
use std::thread;
use std::time::Instant;

fn main() {
    const N: usize = 32768;
    const CHUNKS: usize = 32;
    const CHUNK: usize = 1024;
    const STEPS: usize = 2000;

    let mut x = vec![0.0f32; N];
    let mut y = vec![0.0f32; N];
    let mut vx = vec![0.0f32; N];
    let mut vy = vec![0.0f32; N];

    for i in 0..N {
        let mut s = (i as u32).wrapping_mul(1664525).wrapping_add(1013904223);
        x[i] = (s & 1023) as f32 * (1.0f32 / 1024.0f32);
        s = s.wrapping_mul(1664525).wrapping_add(1013904223);
        y[i] = (s & 1023) as f32 * (1.0f32 / 1024.0f32);
    }

    let cx = 0.5f32;
    let cy = 0.5f32;
    let eps = 0.01f32;
    let pull = 0.0005f32;
    let damp = 0.999f32;
    let dt = 0.016f32;

    let num_threads = thread::available_parallelism().map(|n| n.get()).unwrap_or(4);
    let chunks_per_thread = (CHUNKS + num_threads - 1) / num_threads;
    let elems_per_thread = chunks_per_thread * CHUNK;

    let stop = Arc::new(AtomicBool::new(false));
    let bar = Arc::new(Barrier::new(num_threads + 1));

    let mut sum_x = 0.0f64;
    let mut sum_y = 0.0f64;

    let mut elapsed_ms = 0.0f64;

    thread::scope(|scope| {
        let mut handles = Vec::new();
        for (((xc, yc), vxc), vyc) in x
            .chunks_mut(elems_per_thread)
            .zip(y.chunks_mut(elems_per_thread))
            .zip(vx.chunks_mut(elems_per_thread))
            .zip(vy.chunks_mut(elems_per_thread))
        {
            let stop = Arc::clone(&stop);
            let bar = Arc::clone(&bar);
            handles.push(scope.spawn(move || loop {
                bar.wait();
                if stop.load(Ordering::Acquire) {
                    break;
                }
                let len = xc.len();
                let mut base = 0;
                while base < len {
                    let mut px = [0.0f32; 8];
                    let mut py = [0.0f32; 8];
                    let mut lvx = [0.0f32; 8];
                    let mut lvy = [0.0f32; 8];
                    for j in 0..8 {
                        px[j] = xc[base + j];
                        py[j] = yc[base + j];
                        lvx[j] = vxc[base + j];
                        lvy[j] = vyc[base + j];
                    }
                    for _ in 0..STEPS {
                        for j in 0..8 {
                            let dx = cx - px[j];
                            let dy = cy - py[j];
                            let r2 = dx * dx + dy * dy + eps;
                            let inv = 1.0f32 / r2;
                            lvx[j] = lvx[j] * damp + dx * inv * pull;
                            lvy[j] = lvy[j] * damp + dy * inv * pull;
                            px[j] += lvx[j] * dt;
                            py[j] += lvy[j] * dt;
                        }
                    }
                    for j in 0..8 {
                        xc[base + j] = px[j];
                        yc[base + j] = py[j];
                        vxc[base + j] = lvx[j];
                        vyc[base + j] = lvy[j];
                    }
                    base += 8;
                }
                bar.wait();
            }));
        }

        let t0 = Instant::now();
        bar.wait();
        bar.wait();
        elapsed_ms = t0.elapsed().as_secs_f64() * 1000.0;

        stop.store(true, Ordering::Release);
        bar.wait();
        for h in handles {
            h.join().unwrap();
        }
    });

    for i in 0..N {
        sum_x += x[i] as f64;
        sum_y += y[i] as f64;
    }
    let mps = (N as f64 * STEPS as f64 / 1e6) / (elapsed_ms / 1000.0);
    println!(
        "rust_ecs: bodies={} steps={} sum_x={:.6} sum_y={:.6} elapsed_ms={:.4} mbody_steps_per_sec={:.3}",
        N, STEPS, sum_x, sum_y, elapsed_ms, mps
    );
}

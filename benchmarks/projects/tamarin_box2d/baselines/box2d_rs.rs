// Safe Rust Box2D-lite baseline with flat hash arbiter table and persistent
// Barrier thread pool for --parallel.
use std::sync::Barrier;
use std::thread;
use std::time::Instant;

const NUM_ISLANDS: usize = 16;
const PYRAMID_ROWS: usize = 10;
const MAX_BODIES: usize = 56;
const MAX_ARBITERS: usize = 512;
const HASH_SIZE: usize = 1024;
const HASH_MASK: usize = 1023;
const SOLVER_ITERS: usize = 10;
const NUM_STEPS: usize = 180;

const DT: f32 = 0.016666667;
const INV_DT: f32 = 60.0;
const GRAVITY_Y: f32 = -10.0;
const ALLOWED_PEN: f32 = 0.01;
const BIAS_FACTOR: f32 = 0.2;
const REL_TOL: f32 = 0.95;
const ABS_TOL: f32 = 0.01;

#[derive(Clone, Copy, Default)]
struct Contact {
    px: f32, py: f32, nx: f32, ny: f32,
    r1x: f32, r1y: f32, r2x: f32, r2y: f32,
    sep: f32, pn: f32, pt: f32,
    mass_normal: f32, mass_tangent: f32, bias: f32,
    feature_key: i32,
}

#[derive(Clone, Copy, Default)]
struct ClipVertex { vx: f32, vy: f32, edge1: i32, edge2: i32 }

#[derive(Clone, Copy, Default)]
struct Arbiter {
    b1: usize, b2: usize, key: i32, num_contacts: usize,
    friction: f32, c0: Contact, c1: Contact,
}

#[derive(Clone, Copy, Default)]
#[allow(dead_code)]
struct Body {
    px: f32, py: f32, rot: f32,
    vx: f32, vy: f32, omega: f32,
    fx: f32, fy: f32, torque: f32,
    wx: f32, wy: f32, friction: f32,
    mass: f32, inv_mass: f32, inertia: f32, inv_i: f32,
}

struct Island {
    bodies: Vec<Body>,
    prev_arbs: Vec<Arbiter>,
    cur_arbs: Vec<Arbiter>,
    prev_hash: Vec<i32>,
    cur_hash: Vec<i32>,
    contacts: i64,
}

#[inline] fn absf(x: f32) -> f32 { if x < 0.0 { -x } else { x } }
#[inline] fn minf(a: f32, b: f32) -> f32 { if a < b { a } else { b } }
#[inline] fn maxf(a: f32, b: f32) -> f32 { if a > b { a } else { b } }
#[inline] fn clampf(a: f32, lo: f32, hi: f32) -> f32 { maxf(lo, minf(a, hi)) }
#[inline] fn dot2(ax: f32, ay: f32, bx: f32, by: f32) -> f32 { ax * bx + ay * by }
#[inline] fn cross_vv(ax: f32, ay: f32, bx: f32, by: f32) -> f32 { ax * by - ay * bx }
#[inline] fn signf(x: f32) -> f32 { if x < 0.0 { -1.0 } else { 1.0 } }
#[inline] fn pack_edges(i1: i32, o1: i32, i2: i32, o2: i32) -> i32 { (i1 & 255) | ((o1 & 255) << 8) | ((i2 & 255) << 16) | ((o2 & 255) << 24) }
#[inline] fn flip_edges(k: i32) -> i32 { pack_edges((k >> 16) & 255, (k >> 24) & 255, k & 255, (k >> 8) & 255) }
#[inline] fn hash_pair(key: i32) -> usize {
    let h = (key as u32).wrapping_mul(2654435761);
    ((h ^ (h >> 16)) as usize) & HASH_MASK
}

fn clip_segment_to_line(v_out: &mut [ClipVertex; 2], v_in: &[ClipVertex; 2],
                        nx: f32, ny: f32, offset: f32, clip_edge: i32) -> usize {
    let mut num_out = 0;
    let d0 = nx * v_in[0].vx + ny * v_in[0].vy - offset;
    let d1 = nx * v_in[1].vx + ny * v_in[1].vy - offset;
    if d0 <= 0.0 { v_out[num_out] = v_in[0]; num_out += 1; }
    if d1 <= 0.0 { v_out[num_out] = v_in[1]; num_out += 1; }
    if d0 * d1 < 0.0 && num_out < 2 {
        let interp = d0 / (d0 - d1);
        let (e1, e2) = if d0 > 0.0 { (clip_edge, v_in[0].edge2) } else { (v_in[1].edge1, clip_edge) };
        v_out[num_out] = ClipVertex {
            vx: v_in[0].vx + interp * (v_in[1].vx - v_in[0].vx),
            vy: v_in[0].vy + interp * (v_in[1].vy - v_in[0].vy),
            edge1: e1, edge2: e2,
        };
        num_out += 1;
    }
    num_out
}

fn compute_incident_edge(hx: f32, hy: f32, px: f32, py: f32,
                         r11: f32, r12: f32, r21: f32, r22: f32, nx: f32, ny: f32) -> [ClipVertex; 2] {
    let lnx = -(r11 * nx + r21 * ny);
    let lny = -(r12 * nx + r22 * ny);
    let (c0, c1) = if absf(lnx) > absf(lny) {
        if signf(lnx) > 0.0 {
            (ClipVertex { vx: hx, vy: -hy, edge1: 0, edge2: 3 }, ClipVertex { vx: hx, vy: hy, edge1: 3, edge2: 2 })
        } else {
            (ClipVertex { vx: -hx, vy: hy, edge1: 2, edge2: 1 }, ClipVertex { vx: -hx, vy: -hy, edge1: 1, edge2: 0 })
        }
    } else if signf(lny) > 0.0 {
        (ClipVertex { vx: hx, vy: hy, edge1: 3, edge2: 2 }, ClipVertex { vx: -hx, vy: hy, edge1: 2, edge2: 1 })
    } else {
        (ClipVertex { vx: -hx, vy: -hy, edge1: 1, edge2: 0 }, ClipVertex { vx: hx, vy: -hy, edge1: 0, edge2: 3 })
    };
    [
        ClipVertex { vx: px + r11 * c0.vx + r12 * c0.vy, vy: py + r21 * c0.vx + r22 * c0.vy, edge1: c0.edge1, edge2: c0.edge2 },
        ClipVertex { vx: px + r11 * c1.vx + r12 * c1.vy, vy: py + r21 * c1.vx + r22 * c1.vy, edge1: c1.edge1, edge2: c1.edge2 },
    ]
}

fn collide_boxes(b_a: &Body, b_b: &Body, c_a: f32, s_a: f32, c_b: f32, s_b: f32,
                 mu: f32, b1: usize, b2: usize, key: i32) -> Option<Arbiter> {
    let (h_ax, h_ay) = (0.5 * b_a.wx, 0.5 * b_a.wy);
    let (h_bx, h_by) = (0.5 * b_b.wx, 0.5 * b_b.wy);
    let (a11, a12, a21, a22) = (c_a, -s_a, s_a, c_a);
    let (b11, b12, b21, b22) = (c_b, -s_b, s_b, c_b);
    let (dpx, dpy) = (b_b.px - b_a.px, b_b.py - b_a.py);
    let (d_ax, d_ay) = (a11 * dpx + a21 * dpy, a12 * dpx + a22 * dpy);
    let (d_bx, d_by) = (b11 * dpx + b21 * dpy, b12 * dpx + b22 * dpy);
    let (c11, c12) = (a11 * b11 + a21 * b21, a11 * b12 + a21 * b22);
    let (c21, c22) = (a12 * b11 + a22 * b21, a12 * b12 + a22 * b22);
    let (ac11, ac12, ac21, ac22) = (absf(c11), absf(c12), absf(c21), absf(c22));
    let f_ax = absf(d_ax) - h_ax - (ac11 * h_bx + ac12 * h_by);
    let f_ay = absf(d_ay) - h_ay - (ac21 * h_bx + ac22 * h_by);
    if f_ax > 0.0 || f_ay > 0.0 { return None; }
    let f_bx = absf(d_bx) - h_bx - (ac11 * h_ax + ac21 * h_ay);
    let f_by = absf(d_by) - h_by - (ac12 * h_ax + ac22 * h_ay);
    if f_bx > 0.0 || f_by > 0.0 { return None; }

    let mut axis = 0;
    let mut sep_axis = f_ax;
    let (mut nx, mut ny) = if d_ax > 0.0 { (a11, a21) } else { (-a11, -a21) };
    if f_ay > REL_TOL * sep_axis + ABS_TOL * h_ay { axis = 1; sep_axis = f_ay; nx = if d_ay > 0.0 { a12 } else { -a12 }; ny = if d_ay > 0.0 { a22 } else { -a22 }; }
    if f_bx > REL_TOL * sep_axis + ABS_TOL * h_bx { axis = 2; sep_axis = f_bx; nx = if d_bx > 0.0 { b11 } else { -b11 }; ny = if d_bx > 0.0 { b21 } else { -b21 }; }
    if f_by > REL_TOL * sep_axis + ABS_TOL * h_by { axis = 3; nx = if d_by > 0.0 { b12 } else { -b12 }; ny = if d_by > 0.0 { b22 } else { -b22 }; }

    let (fnx, fny, snx, sny, front, neg_side, pos_side, neg_edge, pos_edge, flip, incident) = match axis {
        0 => {
            let side = dot2(b_a.px, b_a.py, a12, a22);
            (nx, ny, a12, a22, dot2(b_a.px, b_a.py, nx, ny) + h_ax, -side + h_ay, side + h_ay, 3, 1, false,
             compute_incident_edge(h_bx, h_by, b_b.px, b_b.py, b11, b12, b21, b22, nx, ny))
        }
        1 => {
            let side = dot2(b_a.px, b_a.py, a11, a21);
            (nx, ny, a11, a21, dot2(b_a.px, b_a.py, nx, ny) + h_ay, -side + h_ax, side + h_ax, 2, 4, false,
             compute_incident_edge(h_bx, h_by, b_b.px, b_b.py, b11, b12, b21, b22, nx, ny))
        }
        2 => {
            let (fx, fy) = (-nx, -ny);
            let side = dot2(b_b.px, b_b.py, b12, b22);
            (fx, fy, b12, b22, dot2(b_b.px, b_b.py, fx, fy) + h_bx, -side + h_by, side + h_by, 3, 1, true,
             compute_incident_edge(h_ax, h_ay, b_a.px, b_a.py, a11, a12, a21, a22, fx, fy))
        }
        _ => {
            let (fx, fy) = (-nx, -ny);
            let side = dot2(b_b.px, b_b.py, b11, b21);
            (fx, fy, b11, b21, dot2(b_b.px, b_b.py, fx, fy) + h_by, -side + h_bx, side + h_bx, 2, 4, true,
             compute_incident_edge(h_ax, h_ay, b_a.px, b_a.py, a11, a12, a21, a22, fx, fy))
        }
    };

    let mut clip1 = [ClipVertex::default(); 2];
    let mut clip2 = [ClipVertex::default(); 2];
    if clip_segment_to_line(&mut clip1, &incident, -snx, -sny, neg_side, neg_edge) < 2 { return None; }
    if clip_segment_to_line(&mut clip2, &clip1, snx, sny, pos_side, pos_edge) < 2 { return None; }

    let mut arb = Arbiter { b1, b2, key, num_contacts: 0, friction: mu, c0: Contact::default(), c1: Contact::default() };
    for v in &clip2 {
        let sep = dot2(fnx, fny, v.vx, v.vy) - front;
        if sep <= 0.0 {
            let fk = pack_edges(v.edge1, v.edge2, 0, 0);
            let c = Contact {
                px: v.vx - sep * fnx, py: v.vy - sep * fny, nx, ny, sep,
                feature_key: if flip { flip_edges(fk) } else { fk },
                ..Contact::default()
            };
            if arb.num_contacts == 0 { arb.c0 = c; } else { arb.c1 = c; }
            arb.num_contacts += 1;
        }
    }
    if arb.num_contacts > 0 { Some(arb) } else { None }
}

fn new_island() -> Island {
    let mut bodies = vec![Body::default(); MAX_BODIES];
    bodies[0] = Body { px: 0.0, py: -10.0, wx: 100.0, wy: 20.0, friction: 0.2, ..Body::default() };
    let mut idx = 1;
    let mut x0 = -5.0f32;
    let mut y0 = 0.75f32;
    for i in 0..PYRAMID_ROWS {
        let mut x = x0;
        for _ in i..PYRAMID_ROWS {
            let iner = 2.0f32 / 12.0f32;
            bodies[idx] = Body {
                px: x, py: y0, wx: 1.0, wy: 1.0, friction: 0.2,
                mass: 1.0, inv_mass: 1.0, inertia: iner, inv_i: 1.0 / iner,
                ..Body::default()
            };
            idx += 1;
            x += 1.125;
        }
        x0 += 0.5625;
        y0 += 2.0;
    }
    Island {
        bodies,
        prev_arbs: vec![Arbiter::default(); MAX_ARBITERS],
        cur_arbs: vec![Arbiter::default(); MAX_ARBITERS],
        prev_hash: vec![-1; HASH_SIZE],
        cur_hash: vec![-1; HASH_SIZE],
        contacts: 0,
    }
}

#[inline]
fn warm_start(c: &mut Contact, prev: &Arbiter) {
    if prev.num_contacts >= 1 && prev.c0.feature_key == c.feature_key { c.pn = prev.c0.pn; c.pt = prev.c0.pt; }
    else if prev.num_contacts >= 2 && prev.c1.feature_key == c.feature_key { c.pn = prev.c1.pn; c.pt = prev.c1.pt; }
}

#[inline]
fn pre_step_contact(c: &mut Contact, b1: &mut Body, b2: &mut Body) {
    let (r1x, r1y) = (c.px - b1.px, c.py - b1.py);
    let (r2x, r2y) = (c.px - b2.px, c.py - b2.py);
    c.r1x = r1x; c.r1y = r1y; c.r2x = r2x; c.r2y = r2y;
    let rn1 = dot2(r1x, r1y, c.nx, c.ny);
    let rn2 = dot2(r2x, r2y, c.nx, c.ny);
    let k_n = b1.inv_mass + b2.inv_mass
        + b1.inv_i * (dot2(r1x, r1y, r1x, r1y) - rn1 * rn1)
        + b2.inv_i * (dot2(r2x, r2y, r2x, r2y) - rn2 * rn2);
    c.mass_normal = 1.0 / k_n;
    let (tx, ty) = (c.ny, -c.nx);
    let rt1 = dot2(r1x, r1y, tx, ty);
    let rt2 = dot2(r2x, r2y, tx, ty);
    let k_t = b1.inv_mass + b2.inv_mass
        + b1.inv_i * (dot2(r1x, r1y, r1x, r1y) - rt1 * rt1)
        + b2.inv_i * (dot2(r2x, r2y, r2x, r2y) - rt2 * rt2);
    c.mass_tangent = 1.0 / k_t;
    c.bias = -BIAS_FACTOR * INV_DT * minf(0.0, c.sep + ALLOWED_PEN);
    let (px, py) = (c.pn * c.nx + c.pt * tx, c.pn * c.ny + c.pt * ty);
    b1.vx -= b1.inv_mass * px; b1.vy -= b1.inv_mass * py; b1.omega -= b1.inv_i * cross_vv(r1x, r1y, px, py);
    b2.vx += b2.inv_mass * px; b2.vy += b2.inv_mass * py; b2.omega += b2.inv_i * cross_vv(r2x, r2y, px, py);
}

#[inline]
fn solve_contact(c: &mut Contact, b1: &mut Body, b2: &mut Body, friction: f32) {
    let (r1x, r1y, r2x, r2y) = (c.r1x, c.r1y, c.r2x, c.r2y);
    let mut dvx = b2.vx - b2.omega * r2y - b1.vx + b1.omega * r1y;
    let mut dvy = b2.vy + b2.omega * r2x - b1.vy - b1.omega * r1x;
    let vn = dot2(dvx, dvy, c.nx, c.ny);
    let pn0 = c.pn; c.pn = maxf(pn0 + c.mass_normal * (-vn + c.bias), 0.0);
    let d_pn = c.pn - pn0;
    let (pnx, pny) = (d_pn * c.nx, d_pn * c.ny);
    b1.vx -= b1.inv_mass * pnx; b1.vy -= b1.inv_mass * pny; b1.omega -= b1.inv_i * cross_vv(r1x, r1y, pnx, pny);
    b2.vx += b2.inv_mass * pnx; b2.vy += b2.inv_mass * pny; b2.omega += b2.inv_i * cross_vv(r2x, r2y, pnx, pny);

    dvx = b2.vx - b2.omega * r2y - b1.vx + b1.omega * r1y;
    dvy = b2.vy + b2.omega * r2x - b1.vy - b1.omega * r1x;
    let (tx, ty) = (c.ny, -c.nx);
    let vt = dot2(dvx, dvy, tx, ty);
    let max_pt = friction * c.pn;
    let old_pt = c.pt; c.pt = clampf(old_pt + c.mass_tangent * (-vt), -max_pt, max_pt);
    let d_pt = c.pt - old_pt;
    let (ptx, pty) = (d_pt * tx, d_pt * ty);
    b1.vx -= b1.inv_mass * ptx; b1.vy -= b1.inv_mass * pty; b1.omega -= b1.inv_i * cross_vv(r1x, r1y, ptx, pty);
    b2.vx += b2.inv_mass * ptx; b2.vy += b2.inv_mass * pty; b2.omega += b2.inv_i * cross_vv(r2x, r2y, ptx, pty);
}

fn step_island(isl: &mut Island) {
    isl.cur_hash.fill(-1);
    let mut cos_r = [0.0f32; MAX_BODIES];
    let mut sin_r = [0.0f32; MAX_BODIES];
    for i in 0..MAX_BODIES {
        cos_r[i] = (isl.bodies[i].rot as f64).cos() as f32;
        sin_r[i] = (isl.bodies[i].rot as f64).sin() as f32;
    }
    let mut cur_count = 0usize;
    let mut contact_sum = 0i64;
    for i in 0..MAX_BODIES {
        for j in (i + 1)..MAX_BODIES {
            if isl.bodies[i].inv_mass == 0.0 && isl.bodies[j].inv_mass == 0.0 { continue; }
            let md = 0.72 * maxf(isl.bodies[i].wx, isl.bodies[i].wy) + 0.72 * maxf(isl.bodies[j].wx, isl.bodies[j].wy);
            if absf(isl.bodies[j].px - isl.bodies[i].px) > md || absf(isl.bodies[j].py - isl.bodies[i].py) > md { continue; }
            if cur_count >= MAX_ARBITERS { continue; }
            let key = ((i << 16) | j) as i32;
            let mu = ((isl.bodies[i].friction * isl.bodies[j].friction) as f64).sqrt() as f32;
            if let Some(mut arb) = collide_boxes(&isl.bodies[i], &isl.bodies[j], cos_r[i], sin_r[i], cos_r[j], sin_r[j], mu, i, j, key) {
                let slot = hash_pair(key);
                for probe in 0..16 {
                    let entry = isl.prev_hash[(slot + probe) & HASH_MASK];
                    if entry < 0 { break; }
                    let pa = &isl.prev_arbs[entry as usize];
                    if pa.key == key {
                        warm_start(&mut arb.c0, pa);
                        if arb.num_contacts >= 2 { warm_start(&mut arb.c1, pa); }
                        break;
                    }
                }
                for probe in 0..32 {
                    let hs = (slot + probe) & HASH_MASK;
                    if isl.cur_hash[hs] < 0 { isl.cur_hash[hs] = cur_count as i32; break; }
                }
                contact_sum += arb.num_contacts as i64;
                isl.cur_arbs[cur_count] = arb;
                cur_count += 1;
            }
        }
    }
    for b in &mut isl.bodies {
        if b.inv_mass > 0.0 {
            b.vx += DT * (b.fx * b.inv_mass);
            b.vy += DT * (GRAVITY_Y + b.fy * b.inv_mass);
            b.omega += DT * (b.torque * b.inv_i);
        }
    }
    for k in 0..cur_count {
        let arb = &mut isl.cur_arbs[k];
        let (mut b1, mut b2) = (isl.bodies[arb.b1], isl.bodies[arb.b2]);
        pre_step_contact(&mut arb.c0, &mut b1, &mut b2);
        if arb.num_contacts >= 2 { pre_step_contact(&mut arb.c1, &mut b1, &mut b2); }
        isl.bodies[arb.b1] = b1; isl.bodies[arb.b2] = b2;
    }
    for _ in 0..SOLVER_ITERS {
        for k in 0..cur_count {
            let arb = &mut isl.cur_arbs[k];
            let (mut b1, mut b2) = (isl.bodies[arb.b1], isl.bodies[arb.b2]);
            solve_contact(&mut arb.c0, &mut b1, &mut b2, arb.friction);
            if arb.num_contacts >= 2 { solve_contact(&mut arb.c1, &mut b1, &mut b2, arb.friction); }
            isl.bodies[arb.b1] = b1; isl.bodies[arb.b2] = b2;
        }
    }
    for b in &mut isl.bodies {
        if b.inv_mass > 0.0 {
            b.px += DT * b.vx; b.py += DT * b.vy; b.rot += DT * b.omega;
            b.fx = 0.0; b.fy = 0.0; b.torque = 0.0;
        }
    }
    isl.prev_hash.copy_from_slice(&isl.cur_hash);
    isl.prev_arbs[..cur_count].copy_from_slice(&isl.cur_arbs[..cur_count]);
    isl.contacts += contact_sum;
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let use_parallel = args.len() >= 2 && args[1] == "--parallel";
    let mut islands: Vec<Island> = (0..NUM_ISLANDS).map(|_| new_island()).collect();

    let ms = if use_parallel {
        let n_threads = thread::available_parallelism().map(|n| n.get()).unwrap_or(1).min(NUM_ISLANDS);
        let barrier = Barrier::new(n_threads);
        let chunk = (NUM_ISLANDS + n_threads - 1) / n_threads;
        let mut t0 = Instant::now();
        thread::scope(|s| {
            let mut slices: Vec<&mut [Island]> = Vec::new();
            let mut rest = islands.as_mut_slice();
            while !rest.is_empty() {
                let take = chunk.min(rest.len());
                let (h, t) = rest.split_at_mut(take);
                slices.push(h);
                rest = t;
            }
            let b_ref = &barrier;
            let mut it = slices.into_iter();
            let main_sl = it.next().unwrap();
            for sl in it {
                s.spawn(move || {
                    b_ref.wait();
                    for _ in 0..NUM_STEPS {
                        for isl in sl.iter_mut() { step_island(isl); }
                        b_ref.wait();
                    }
                });
            }
            b_ref.wait();
            t0 = Instant::now();
            for _ in 0..NUM_STEPS {
                for isl in main_sl.iter_mut() { step_island(isl); }
                b_ref.wait();
            }
        });
        t0.elapsed().as_secs_f64() * 1000.0
    } else {
        let t0 = Instant::now();
        for _ in 0..NUM_STEPS {
            for isl in &mut islands { step_island(isl); }
        }
        t0.elapsed().as_secs_f64() * 1000.0
    };

    let mut total_contacts = 0i64;
    let (mut sum_x, mut sum_y, mut sum_rot) = (0.0f64, 0.0f64, 0.0f64);
    for isl in &islands {
        total_contacts += isl.contacts;
        for b in &isl.bodies {
            sum_x += b.px as f64; sum_y += b.py as f64; sum_rot += b.rot as f64;
        }
    }
    println!(
        "mode={} bodies={} steps={} contacts={} sum_x={:.3} sum_y={:.3} sum_rot={:.3} ms={:.2}",
        if use_parallel { "parallel" } else { "single" },
        NUM_ISLANDS * MAX_BODIES, NUM_STEPS, total_contacts, sum_x, sum_y, sum_rot, ms
    );
}

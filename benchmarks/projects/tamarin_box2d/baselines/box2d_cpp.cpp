// Clang C++20 Box2D-lite baseline with flat hash arbiter table and persistent
// std::barrier thread pool for --parallel.
#include <algorithm>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

static constexpr int NUM_ISLANDS = 16;
static constexpr int PYRAMID_ROWS = 10;
static constexpr int MAX_BODIES = 56;
static constexpr int MAX_ARBITERS = 512;
static constexpr int HASH_SIZE = 1024;
static constexpr int HASH_MASK = 1023;
static constexpr int SOLVER_ITERS = 10;
static constexpr int NUM_STEPS = 180;

static constexpr float DT = 0.016666667f;
static constexpr float INV_DT = 60.0f;
static constexpr float GRAVITY_Y = -10.0f;
static constexpr float ALLOWED_PEN = 0.01f;
static constexpr float BIAS_FACTOR = 0.2f;
static constexpr float REL_TOL = 0.95f;
static constexpr float ABS_TOL = 0.01f;

struct Contact {
    float px = 0, py = 0, nx = 0, ny = 0;
    float r1x = 0, r1y = 0, r2x = 0, r2y = 0;
    float sep = 0, pn = 0, pt = 0;
    float massNormal = 0, massTangent = 0, bias = 0;
    int featureKey = 0;
};

struct ClipVertex { float vx = 0, vy = 0; int edge1 = 0, edge2 = 0; };

struct Arbiter {
    int b1 = 0, b2 = 0, key = 0, numContacts = 0;
    float friction = 0;
    Contact c0{}, c1{};
};

struct Body {
    float px = 0, py = 0, rot = 0;
    float vx = 0, vy = 0, omega = 0;
    float fx = 0, fy = 0, torque = 0;
    float wx = 0, wy = 0, friction = 0;
    float mass = 0, invMass = 0, inertia = 0, invI = 0;
};

static inline float absf(float x) { return x < 0.0f ? -x : x; }
static inline float minf(float a, float b) { return a < b ? a : b; }
static inline float maxf(float a, float b) { return a > b ? a : b; }
static inline float clampf(float a, float lo, float hi) { return maxf(lo, minf(a, hi)); }
static inline float dot2(float ax, float ay, float bx, float by) { return ax * bx + ay * by; }
static inline float cross_vv(float ax, float ay, float bx, float by) { return ax * by - ay * bx; }
static inline float signf(float x) { return x < 0.0f ? -1.0f : 1.0f; }

static inline int pack_edges(int in1, int out1, int in2, int out2) {
    return (in1 & 255) | ((out1 & 255) << 8) | ((in2 & 255) << 16) | ((out2 & 255) << 24);
}
static inline int flip_edges(int key) {
    return pack_edges((key >> 16) & 255, (key >> 24) & 255, key & 255, (key >> 8) & 255);
}

static int clip_segment_to_line(ClipVertex vOut[2], const ClipVertex vIn[2],
                                float nx, float ny, float offset, int clipEdge) {
    int numOut = 0;
    float d0 = nx * vIn[0].vx + ny * vIn[0].vy - offset;
    float d1 = nx * vIn[1].vx + ny * vIn[1].vy - offset;
    if (d0 <= 0.0f) vOut[numOut++] = vIn[0];
    if (d1 <= 0.0f) vOut[numOut++] = vIn[1];
    if (d0 * d1 < 0.0f && numOut < 2) {
        float interp = d0 / (d0 - d1);
        ClipVertex cv{};
        cv.vx = vIn[0].vx + interp * (vIn[1].vx - vIn[0].vx);
        cv.vy = vIn[0].vy + interp * (vIn[1].vy - vIn[0].vy);
        if (d0 > 0.0f) { cv.edge1 = clipEdge; cv.edge2 = vIn[0].edge2; }
        else { cv.edge1 = vIn[1].edge1; cv.edge2 = clipEdge; }
        vOut[numOut++] = cv;
    }
    return numOut;
}

static void compute_incident_edge(ClipVertex c[2], float hx, float hy, float px, float py,
                                  float r11, float r12, float r21, float r22, float nx, float ny) {
    float lnx = -(r11 * nx + r21 * ny);
    float lny = -(r12 * nx + r22 * ny);
    ClipVertex c0{}, c1{};
    if (absf(lnx) > absf(lny)) {
        if (signf(lnx) > 0.0f) { c0 = { hx, -hy, 0, 3 }; c1 = { hx,  hy, 3, 2 }; }
        else                   { c0 = {-hx,  hy, 2, 1 }; c1 = {-hx, -hy, 1, 0 }; }
    } else {
        if (signf(lny) > 0.0f) { c0 = { hx,  hy, 3, 2 }; c1 = {-hx,  hy, 2, 1 }; }
        else                   { c0 = {-hx, -hy, 1, 0 }; c1 = { hx, -hy, 0, 3 }; }
    }
    c[0] = { px + r11 * c0.vx + r12 * c0.vy, py + r21 * c0.vx + r22 * c0.vy, c0.edge1, c0.edge2 };
    c[1] = { px + r11 * c1.vx + r12 * c1.vy, py + r21 * c1.vx + r22 * c1.vy, c1.edge1, c1.edge2 };
}

static int collide_boxes(const Body& bA, const Body& bB, float cA, float sA, float cB, float sB,
                         float mu, int b1Idx, int b2Idx, int key, Arbiter& outArb) {
    float hAx = 0.5f * bA.wx, hAy = 0.5f * bA.wy;
    float hBx = 0.5f * bB.wx, hBy = 0.5f * bB.wy;
    float a11 = cA, a12 = -sA, a21 = sA, a22 = cA;
    float b11 = cB, b12 = -sB, b21 = sB, b22 = cB;
    float dpx = bB.px - bA.px, dpy = bB.py - bA.py;
    float dAx = a11 * dpx + a21 * dpy, dAy = a12 * dpx + a22 * dpy;
    float dBx = b11 * dpx + b21 * dpy, dBy = b12 * dpx + b22 * dpy;
    float c11 = a11 * b11 + a21 * b21, c12 = a11 * b12 + a21 * b22;
    float c21 = a12 * b11 + a22 * b21, c22 = a12 * b12 + a22 * b22;
    float ac11 = absf(c11), ac12 = absf(c12), ac21 = absf(c21), ac22 = absf(c22);
    float fAx = absf(dAx) - hAx - (ac11 * hBx + ac12 * hBy);
    float fAy = absf(dAy) - hAy - (ac21 * hBx + ac22 * hBy);
    if (fAx > 0.0f || fAy > 0.0f) return 0;
    float fBx = absf(dBx) - hBx - (ac11 * hAx + ac21 * hAy);
    float fBy = absf(dBy) - hBy - (ac12 * hAx + ac22 * hAy);
    if (fBx > 0.0f || fBy > 0.0f) return 0;

    int axis = 0;
    float separation = fAx;
    float nx = dAx > 0.0f ? a11 : -a11, ny = dAx > 0.0f ? a21 : -a21;
    if (fAy > REL_TOL * separation + ABS_TOL * hAy) { axis = 1; separation = fAy; nx = dAy > 0.0f ? a12 : -a12; ny = dAy > 0.0f ? a22 : -a22; }
    if (fBx > REL_TOL * separation + ABS_TOL * hBx) { axis = 2; separation = fBx; nx = dBx > 0.0f ? b11 : -b11; ny = dBx > 0.0f ? b21 : -b21; }
    if (fBy > REL_TOL * separation + ABS_TOL * hBy) { axis = 3; separation = fBy; nx = dBy > 0.0f ? b12 : -b12; ny = dBy > 0.0f ? b22 : -b22; }

    float fnx = 0, fny = 0, snx = 0, sny = 0, front = 0, negSide = 0, posSide = 0;
    int negEdge = 0, posEdge = 0;
    bool flip = false;
    ClipVertex incident[2];
    if (axis == 0) {
        fnx = nx; fny = ny; front = dot2(bA.px, bA.py, fnx, fny) + hAx;
        snx = a12; sny = a22; float side = dot2(bA.px, bA.py, snx, sny);
        negSide = -side + hAy; posSide = side + hAy; negEdge = 3; posEdge = 1;
        compute_incident_edge(incident, hBx, hBy, bB.px, bB.py, b11, b12, b21, b22, fnx, fny);
    } else if (axis == 1) {
        fnx = nx; fny = ny; front = dot2(bA.px, bA.py, fnx, fny) + hAy;
        snx = a11; sny = a21; float side = dot2(bA.px, bA.py, snx, sny);
        negSide = -side + hAx; posSide = side + hAx; negEdge = 2; posEdge = 4;
        compute_incident_edge(incident, hBx, hBy, bB.px, bB.py, b11, b12, b21, b22, fnx, fny);
    } else if (axis == 2) {
        flip = true; fnx = -nx; fny = -ny; front = dot2(bB.px, bB.py, fnx, fny) + hBx;
        snx = b12; sny = b22; float side = dot2(bB.px, bB.py, snx, sny);
        negSide = -side + hBy; posSide = side + hBy; negEdge = 3; posEdge = 1;
        compute_incident_edge(incident, hAx, hAy, bA.px, bA.py, a11, a12, a21, a22, fnx, fny);
    } else {
        flip = true; fnx = -nx; fny = -ny; front = dot2(bB.px, bB.py, fnx, fny) + hBy;
        snx = b11; sny = b21; float side = dot2(bB.px, bB.py, snx, sny);
        negSide = -side + hBx; posSide = side + hBx; negEdge = 2; posEdge = 4;
        compute_incident_edge(incident, hAx, hAy, bA.px, bA.py, a11, a12, a21, a22, fnx, fny);
    }

    ClipVertex clip1[2], clip2[2];
    int np = clip_segment_to_line(clip1, incident, -snx, -sny, negSide, negEdge);
    if (np < 2) return 0;
    np = clip_segment_to_line(clip2, clip1, snx, sny, posSide, posEdge);
    if (np < 2) return 0;

    int numContacts = 0;
    outArb.b1 = b1Idx; outArb.b2 = b2Idx; outArb.key = key; outArb.friction = mu;
    for (int i = 0; i < 2; ++i) {
        float sep = dot2(fnx, fny, clip2[i].vx, clip2[i].vy) - front;
        if (sep <= 0.0f) {
            Contact c{};
            c.sep = sep; c.nx = nx; c.ny = ny;
            c.px = clip2[i].vx - sep * fnx; c.py = clip2[i].vy - sep * fny;
            int fk = pack_edges(clip2[i].edge1, clip2[i].edge2, 0, 0);
            c.featureKey = flip ? flip_edges(fk) : fk;
            if (numContacts == 0) outArb.c0 = c; else outArb.c1 = c;
            ++numContacts;
        }
    }
    outArb.numContacts = numContacts;
    return numContacts;
}

static inline int hash_pair(int key) {
    uint32_t h = (uint32_t)key * 2654435761u;
    return (int)((h ^ (h >> 16)) & (uint32_t)HASH_MASK);
}

static void init_island(Body* bodies) {
    bodies[0] = { 0.0f, -10.0f, 0.0f, 0,0,0, 0,0,0, 100.0f, 20.0f, 0.2f, 0,0,0,0 };
    int idx = 1;
    float x0 = -5.0f, y0 = 0.75f;
    for (int i = 0; i < PYRAMID_ROWS; ++i) {
        float x = x0;
        for (int j = i; j < PYRAMID_ROWS; ++j) {
            float iner = 2.0f / 12.0f;
            bodies[idx++] = { x, y0, 0.0f, 0,0,0, 0,0,0, 1.0f, 1.0f, 0.2f, 1.0f, 1.0f, iner, 1.0f / iner };
            x += 1.125f;
        }
        x0 += 0.5625f;
        y0 += 2.0f;
    }
}

static inline void warm_start_contact(Contact& c, const Arbiter& prev) {
    if (prev.numContacts >= 1 && prev.c0.featureKey == c.featureKey) { c.pn = prev.c0.pn; c.pt = prev.c0.pt; }
    else if (prev.numContacts >= 2 && prev.c1.featureKey == c.featureKey) { c.pn = prev.c1.pn; c.pt = prev.c1.pt; }
}

static inline void pre_step_contact(Contact& c, Body& b1, Body& b2, float invDt) {
    float r1x = c.px - b1.px, r1y = c.py - b1.py;
    float r2x = c.px - b2.px, r2y = c.py - b2.py;
    c.r1x = r1x; c.r1y = r1y; c.r2x = r2x; c.r2y = r2y;
    float rn1 = dot2(r1x, r1y, c.nx, c.ny), rn2 = dot2(r2x, r2y, c.nx, c.ny);
    float kNormal = b1.invMass + b2.invMass
        + b1.invI * (dot2(r1x, r1y, r1x, r1y) - rn1 * rn1)
        + b2.invI * (dot2(r2x, r2y, r2x, r2y) - rn2 * rn2);
    c.massNormal = 1.0f / kNormal;
    float tx = c.ny, ty = -c.nx;
    float rt1 = dot2(r1x, r1y, tx, ty), rt2 = dot2(r2x, r2y, tx, ty);
    float kTangent = b1.invMass + b2.invMass
        + b1.invI * (dot2(r1x, r1y, r1x, r1y) - rt1 * rt1)
        + b2.invI * (dot2(r2x, r2y, r2x, r2y) - rt2 * rt2);
    c.massTangent = 1.0f / kTangent;
    c.bias = -BIAS_FACTOR * invDt * minf(0.0f, c.sep + ALLOWED_PEN);
    float Px = c.pn * c.nx + c.pt * tx, Py = c.pn * c.ny + c.pt * ty;
    b1.vx -= b1.invMass * Px; b1.vy -= b1.invMass * Py; b1.omega -= b1.invI * cross_vv(r1x, r1y, Px, Py);
    b2.vx += b2.invMass * Px; b2.vy += b2.invMass * Py; b2.omega += b2.invI * cross_vv(r2x, r2y, Px, Py);
}

static inline void solve_contact(Contact& c, Body& b1, Body& b2, float friction) {
    float r1x = c.r1x, r1y = c.r1y, r2x = c.r2x, r2y = c.r2y;
    float dvx = b2.vx - b2.omega * r2y - b1.vx + b1.omega * r1y;
    float dvy = b2.vy + b2.omega * r2x - b1.vy - b1.omega * r1x;
    float vn = dot2(dvx, dvy, c.nx, c.ny);
    float dPn = c.massNormal * (-vn + c.bias);
    float pn0 = c.pn; c.pn = maxf(pn0 + dPn, 0.0f); dPn = c.pn - pn0;
    float Pnx = dPn * c.nx, Pny = dPn * c.ny;
    b1.vx -= b1.invMass * Pnx; b1.vy -= b1.invMass * Pny; b1.omega -= b1.invI * cross_vv(r1x, r1y, Pnx, Pny);
    b2.vx += b2.invMass * Pnx; b2.vy += b2.invMass * Pny; b2.omega += b2.invI * cross_vv(r2x, r2y, Pnx, Pny);

    dvx = b2.vx - b2.omega * r2y - b1.vx + b1.omega * r1y;
    dvy = b2.vy + b2.omega * r2x - b1.vy - b1.omega * r1x;
    float tx = c.ny, ty = -c.nx;
    float vt = dot2(dvx, dvy, tx, ty);
    float dPt = c.massTangent * (-vt);
    float maxPt = friction * c.pn;
    float oldPt = c.pt; c.pt = clampf(oldPt + dPt, -maxPt, maxPt); dPt = c.pt - oldPt;
    float Ptx = dPt * tx, Pty = dPt * ty;
    b1.vx -= b1.invMass * Ptx; b1.vy -= b1.invMass * Pty; b1.omega -= b1.invI * cross_vv(r1x, r1y, Ptx, Pty);
    b2.vx += b2.invMass * Ptx; b2.vy += b2.invMass * Pty; b2.omega += b2.invI * cross_vv(r2x, r2y, Ptx, Pty);
}

static long long step_island(int isl, Body* allBodies, Arbiter* prevArbs, int* prevHash,
                             Arbiter* curArbs, int* curHash, int* prevCount) {
    Body* bodies = allBodies + isl * MAX_BODIES;
    Arbiter* pArb = prevArbs + isl * MAX_ARBITERS;
    Arbiter* cArb = curArbs + isl * MAX_ARBITERS;
    int* pHash = prevHash + isl * HASH_SIZE;
    int* cHash = curHash + isl * HASH_SIZE;
    std::fill(cHash, cHash + HASH_SIZE, -1);

    float cosR[MAX_BODIES], sinR[MAX_BODIES];
    for (int i = 0; i < MAX_BODIES; ++i) {
        cosR[i] = (float)std::cos((double)bodies[i].rot);
        sinR[i] = (float)std::sin((double)bodies[i].rot);
    }
    int curCount = 0;
    long long contactSum = 0;
    for (int i = 0; i < MAX_BODIES; ++i) {
        for (int j = i + 1; j < MAX_BODIES; ++j) {
            if (bodies[i].invMass == 0.0f && bodies[j].invMass == 0.0f) continue;
            float radA = 0.72f * maxf(bodies[i].wx, bodies[i].wy);
            float radB = 0.72f * maxf(bodies[j].wx, bodies[j].wy);
            float md = radA + radB;
            if (absf(bodies[j].px - bodies[i].px) > md || absf(bodies[j].py - bodies[i].py) > md) continue;
            if (curCount >= MAX_ARBITERS) continue;
            int key = (i << 16) | j;
            float mu = (float)std::sqrt((double)(bodies[i].friction * bodies[j].friction));
            Arbiter arb{};
            int nc = collide_boxes(bodies[i], bodies[j], cosR[i], sinR[i], cosR[j], sinR[j], mu, i, j, key, arb);
            if (nc > 0) {
                int slot = hash_pair(key);
                for (int probe = 0; probe < 16; ++probe) {
                    int entry = pHash[(slot + probe) & HASH_MASK];
                    if (entry < 0) break;
                    if (pArb[entry].key == key) {
                        warm_start_contact(arb.c0, pArb[entry]);
                        if (arb.numContacts >= 2) warm_start_contact(arb.c1, pArb[entry]);
                        break;
                    }
                }
                for (int probe = 0; probe < 32; ++probe) {
                    int hs = (slot + probe) & HASH_MASK;
                    if (cHash[hs] < 0) { cHash[hs] = curCount; break; }
                }
                cArb[curCount++] = arb;
                contactSum += nc;
            }
        }
    }
    for (int i = 0; i < MAX_BODIES; ++i) {
        if (bodies[i].invMass > 0.0f) {
            bodies[i].vx += DT * (bodies[i].fx * bodies[i].invMass);
            bodies[i].vy += DT * (GRAVITY_Y + bodies[i].fy * bodies[i].invMass);
            bodies[i].omega += DT * (bodies[i].torque * bodies[i].invI);
        }
    }
    for (int k = 0; k < curCount; ++k) {
        pre_step_contact(cArb[k].c0, bodies[cArb[k].b1], bodies[cArb[k].b2], INV_DT);
        if (cArb[k].numContacts >= 2) pre_step_contact(cArb[k].c1, bodies[cArb[k].b1], bodies[cArb[k].b2], INV_DT);
    }
    for (int it = 0; it < SOLVER_ITERS; ++it) {
        for (int k = 0; k < curCount; ++k) {
            solve_contact(cArb[k].c0, bodies[cArb[k].b1], bodies[cArb[k].b2], cArb[k].friction);
            if (cArb[k].numContacts >= 2) solve_contact(cArb[k].c1, bodies[cArb[k].b1], bodies[cArb[k].b2], cArb[k].friction);
        }
    }
    for (int i = 0; i < MAX_BODIES; ++i) {
        if (bodies[i].invMass > 0.0f) {
            bodies[i].px += DT * bodies[i].vx;
            bodies[i].py += DT * bodies[i].vy;
            bodies[i].rot += DT * bodies[i].omega;
            bodies[i].fx = 0.0f; bodies[i].fy = 0.0f; bodies[i].torque = 0.0f;
        }
    }
    std::memcpy(pHash, cHash, HASH_SIZE * sizeof(int));
    std::memcpy(pArb, cArb, (size_t)curCount * sizeof(Arbiter));
    prevCount[isl] = curCount;
    return contactSum;
}

int main(int argc, char** argv) {
    bool useParallel = (argc >= 2 && std::strcmp(argv[1], "--parallel") == 0);
    std::vector<Body> allBodies(NUM_ISLANDS * MAX_BODIES);
    std::vector<Arbiter> prevArbs(NUM_ISLANDS * MAX_ARBITERS);
    std::vector<Arbiter> curArbs(NUM_ISLANDS * MAX_ARBITERS);
    std::vector<int> prevHash(NUM_ISLANDS * HASH_SIZE, -1);
    std::vector<int> curHash(NUM_ISLANDS * HASH_SIZE, -1);
    std::vector<int> prevCount(NUM_ISLANDS, 0);
    std::vector<long long> islContacts(NUM_ISLANDS, 0);
    for (int isl = 0; isl < NUM_ISLANDS; ++isl) init_island(allBodies.data() + isl * MAX_BODIES);

    auto t0 = std::chrono::steady_clock::now();
    if (useParallel) {
        int nThreads = std::min(NUM_ISLANDS, std::max(1, (int)std::thread::hardware_concurrency()));
        std::barrier sync(nThreads);
        std::vector<std::thread> pool;
        pool.reserve((size_t)(nThreads - 1));
        auto worker = [&](int tid) {
            if (tid == 0) {
                sync.arrive_and_wait();
                t0 = std::chrono::steady_clock::now();
            } else {
                sync.arrive_and_wait();
            }
            for (int s = 0; s < NUM_STEPS; ++s) {
                for (int isl = tid; isl < NUM_ISLANDS; isl += nThreads) {
                    islContacts[isl] += step_island(isl, allBodies.data(), prevArbs.data(), prevHash.data(),
                                                    curArbs.data(), curHash.data(), prevCount.data());
                }
                sync.arrive_and_wait();
            }
        };
        for (int tid = 1; tid < nThreads; ++tid) pool.emplace_back(worker, tid);
        worker(0);
        for (auto& th : pool) th.join();
    } else {
        t0 = std::chrono::steady_clock::now();
        for (int s = 0; s < NUM_STEPS; ++s) {
            for (int isl = 0; isl < NUM_ISLANDS; ++isl) {
                islContacts[isl] += step_island(isl, allBodies.data(), prevArbs.data(), prevHash.data(),
                                                curArbs.data(), curHash.data(), prevCount.data());
            }
        }
    }
    auto t1 = std::chrono::steady_clock::now();
    double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

    long long totalContacts = 0;
    double sumX = 0, sumY = 0, sumRot = 0;
    for (int isl = 0; isl < NUM_ISLANDS; ++isl) {
        totalContacts += islContacts[isl];
        for (int i = 0; i < MAX_BODIES; ++i) {
            const Body& b = allBodies[isl * MAX_BODIES + i];
            sumX += (double)b.px; sumY += (double)b.py; sumRot += (double)b.rot;
        }
    }
    std::printf("mode=%s bodies=%d steps=%d contacts=%lld sum_x=%.3f sum_y=%.3f sum_rot=%.3f ms=%.2f\n",
                useParallel ? "parallel" : "single", NUM_ISLANDS * MAX_BODIES, NUM_STEPS,
                totalContacts, sumX, sumY, sumRot, ms);
    return 0;
}

// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Game-like code compiled from this one source for the guest (workload.cpp) and for the host
// (native_ref.cpp). It covers what the functions taken from games leave out: calls between small
// functions, virtual methods, callbacks, reference counts. NOINLINE marks what sits in another file.
// Everything lives in the block of memory the caller gives, so the guest and the host need no loader.

#include "workload_list.h"

namespace Work {

using u8 = unsigned char;
using u16 = unsigned short;
using u32 = unsigned int;
using u64 = unsigned long long;
using s32 = int;
using s64 = long long;
using f4 = float __attribute__((vector_size(16)));
#define WORK_NOINLINE __attribute__((noinline))

struct Heap {
    u64 ready;
    u64 seed;
    alignas(64) u8 bytes[250000];

    template <typename T>
    T* As() {
        return reinterpret_cast<T*>(bytes);
    }
    u32 Next() {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        return static_cast<u32>(seed >> 33);
    }
    float Real(float lo, float hi) { return lo + (hi - lo) * static_cast<float>(Next() & 0xFFFF) / 65536.0f; }
};

inline u32 Bits(float f) {
    u32 v;
    __builtin_memcpy(&v, &f, 4);
    return v;
}

// ---- actors with virtual updates over a small vector library ----
struct Vec {
    float x, y, z;
};
WORK_NOINLINE float Dot(const Vec& a, const Vec& b) {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}
WORK_NOINLINE Vec Mul(const Vec& a, float s) {
    return {a.x * s, a.y * s, a.z * s};
}
WORK_NOINLINE Vec Add(const Vec& a, const Vec& b) {
    return {a.x + b.x, a.y + b.y, a.z + b.z};
}
WORK_NOINLINE bool Normalize(Vec& v) {
    const float n = Dot(v, v);
    if (n < 1e-8f) return false;
    v = Mul(v, 1.0f / __builtin_sqrtf(n));
    return true;
}
struct World;
struct Actor {
    void (*const* vtable)(Actor*, World*, float);
    Vec at, speed;
    float health, range;
    u32 flags, target;
};
struct World {
    Actor actors[128];
    void (*tables[4][3])(Actor*, World*, float);
    u32 events;
};
WORK_NOINLINE Actor* Target(World* w, const Actor* a) {
    return a->target < 128 ? &w->actors[a->target] : nullptr;
}
WORK_NOINLINE bool IsAlive(const Actor* a) {
    return (a->flags & 1) != 0 && a->health > 0.0f;
}
void Tick(Actor* a, World*, float dt) {
    a->at = Add(a->at, Mul(a->speed, dt));
}
void TickChase(Actor* a, World* w, float dt) {
    if (const Actor* t = Target(w, a); t && IsAlive(t)) {
        Vec to = Add(t->at, Mul(a->at, -1.0f));
        if (Normalize(to)) a->speed = Mul(to, a->range);
    }
    a->vtable[1](a, w, dt);
}
void TickFade(Actor* a, World* w, float dt) {
    a->health -= dt;
    if (!IsAlive(a)) {
        a->health = 50.0f + a->range;
        ++w->events;
    }
    a->vtable[1](a, w, dt);
}
void TickBounce(Actor* a, World* w, float dt) {
    if (Dot(a->at, a->at) > 10000.0f) a->speed = Mul(a->speed, -1.0f);
    a->vtable[1](a, w, dt);
}
void Hit(Actor* a, World* w, float power) {
    a->health -= power;
    w->events += a->flags >> 1 & 1;
}
void InitActors(Heap& h) {
    World* w = h.As<World>();
    void (*const kinds[4])(Actor*, World*, float) = {Tick, TickChase, TickFade, TickBounce};
    for (int k = 0; k < 4; ++k) w->tables[k][0] = kinds[k], w->tables[k][1] = Tick, w->tables[k][2] = Hit;
    for (Actor& a : w->actors) {
        a = {w->tables[h.Next() % 4], {h.Real(-90, 90), h.Real(-9, 9), h.Real(-90, 90)}, {h.Real(-3, 3), 0, h.Real(-3, 3)},
             h.Real(1, 100), h.Real(1, 5), h.Next() % 8 ? 1u : 3u, h.Next() % 140};
    }
}
u64 RunActors(Heap& h) {
    World* w = h.As<World>();
    for (Actor& a : w->actors) {
        a.vtable[0](&a, w, 0.016f);
        if (a.flags & 2) a.vtable[2](&a, w, 0.01f);
    }
    return Bits(w->actors[5].at.x) ^ u64{w->events} << 32;
}

// ---- skeleton: 3x4 matrices multiplied down a hierarchy ----
struct Mat {
    f4 row[3];
};
struct Skeleton {
    Mat local[64], world[64];
    s32 parent[64];
};
WORK_NOINLINE void Multiply(Mat& out, const Mat& a, const Mat& b) {
    for (int i = 0; i < 3; ++i) {
        const f4 r = a.row[i];
        out.row[i] = b.row[0] * r[0] + b.row[1] * r[1] + b.row[2] * r[2] + f4{0, 0, 0, r[3]};
    }
}
WORK_NOINLINE f4 Transform(const Mat& m, f4 p) {
    f4 a = m.row[0] * p, b = m.row[1] * p, c = m.row[2] * p;
    return {a[0] + a[1] + a[2] + m.row[0][3], b[0] + b[1] + b[2] + m.row[1][3], c[0] + c[1] + c[2] + m.row[2][3], 1.0f};
}
void InitSkeleton(Heap& h) {
    Skeleton* s = h.As<Skeleton>();
    for (int i = 0; i < 64; ++i) {
        for (f4& r : s->local[i].row) r = {h.Real(-.5f, .5f), h.Real(-.5f, .5f), h.Real(-.5f, .5f), h.Real(-1, 1)};
        s->parent[i] = i ? static_cast<s32>(h.Next() % static_cast<u32>(i)) : -1;
    }
}
u64 RunSkeleton(Heap& h) {
    Skeleton* s = h.As<Skeleton>();
    f4 low = {9, 9, 9, 9};
    for (int i = 0; i < 64; ++i) {
        const s32 p = s->parent[i];
        if (p < 0) s->world[i] = s->local[i];
        else Multiply(s->world[i], s->world[p], s->local[i]);
        const f4 at = Transform(s->world[i], f4{1, 2, 3, 1});
        low = low < at ? low : at;
    }
    s->local[0].row[0][3] += 0.25f;
    return Bits(low[0]) ^ u64{Bits(low[2])} << 32;
}

// ---- name table: hashed strings, chains of indices ----
struct Names {
    struct Entry {
        u64 hash;
        s32 next;
        u32 size;
        char text[24];
        u32 hits, pad;
    } entries[512];
    s32 buckets[256];
    u32 query;
};
WORK_NOINLINE u64 HashText(const char* p, u32 n) {
    u64 h = 0xcbf29ce484222325ull;
    for (u32 i = 0; i < n; ++i) h = (h ^ static_cast<u8>(p[i])) * 0x100000001b3ull;
    return h;
}
WORK_NOINLINE bool SameText(const char* a, const char* b, u32 n) {
    for (; n >= 8; n -= 8, a += 8, b += 8) {
        u64 x, y;
        __builtin_memcpy(&x, a, 8);
        __builtin_memcpy(&y, b, 8);
        if (x != y) return false;
    }
    while (n--) {
        if (*a++ != *b++) return false;
    }
    return true;
}
WORK_NOINLINE Names::Entry* FindName(Names* t, const char* text, u32 size) {
    const u64 hash = HashText(text, size);
    for (s32 i = t->buckets[hash & 255]; i >= 0; i = t->entries[i].next) {
        Names::Entry& e = t->entries[i];
        if (e.hash == hash && e.size == size && SameText(e.text, text, size)) return &e;
    }
    return nullptr;
}
void InitNames(Heap& h) {
    Names* t = h.As<Names>();
    for (s32& b : t->buckets) b = -1;
    for (s32 i = 0; i < 512; ++i) {
        Names::Entry& e = t->entries[i];
        e.size = 5 + h.Next() % 18;
        for (u32 k = 0; k < e.size; ++k) e.text[k] = static_cast<char>('a' + h.Next() % 26);
        e.hash = HashText(e.text, e.size);
        e.next = t->buckets[e.hash & 255];
        t->buckets[e.hash & 255] = i;
        e.hits = 0;
    }
    t->query = 1;
}
u64 RunNames(Heap& h) {
    Names* t = h.As<Names>();
    u64 sum = 0;
    for (int k = 0; k < 64; ++k) {
        t->query = t->query * 1664525u + 1013904223u;
        const Names::Entry& q = t->entries[t->query >> 23];
        char text[24];
        __builtin_memcpy(text, q.text, 24);
        if (t->query & 0x700) {
            if (Names::Entry* e = FindName(t, text, q.size)) sum += ++e->hits;
        } else {
            text[2] = '_';
            sum += FindName(t, text, q.size) != nullptr;
        }
    }
    return sum;
}

// ---- sorting draws with a comparison callback ----
struct Draw {
    u64 key;
    u32 mesh;
    float depth;
};
struct Draws {
    Draw items[256];
    u32 seed;
    bool (*less)(const Draw&, const Draw&);
};
bool DrawLess(const Draw& a, const Draw& b) {
    if (a.key != b.key) return a.key < b.key;
    return a.depth < b.depth;
}
WORK_NOINLINE void SortDraws(Draw* a, s64 lo, s64 hi, bool (*less)(const Draw&, const Draw&)) {
    while (hi - lo > 12) {
        const Draw pivot = a[lo + (hi - lo) / 2];
        s64 i = lo, j = hi;
        while (i <= j) {
            while (less(a[i], pivot)) ++i;
            while (less(pivot, a[j])) --j;
            if (i <= j) {
                const Draw t = a[i];
                a[i++] = a[j];
                a[j--] = t;
            }
        }
        if (j - lo < hi - i) SortDraws(a, lo, j, less), lo = i;
        else SortDraws(a, i, hi, less), hi = j;
    }
    for (s64 i = lo + 1; i <= hi; ++i) {
        const Draw t = a[i];
        s64 j = i - 1;
        for (; j >= lo && less(t, a[j]); --j) a[j + 1] = a[j];
        a[j + 1] = t;
    }
}
void InitDraws(Heap& h) {
    Draws* d = h.As<Draws>();
    d->less = DrawLess;
    d->seed = 7;
}
u64 RunDraws(Heap& h) {
    Draws* d = h.As<Draws>();
    for (Draw& x : d->items) {
        d->seed = d->seed * 1664525u + 1013904223u;
        x = {d->seed >> 26, d->seed >> 8 & 0xFFF, static_cast<float>(d->seed & 0xFFFFF)};
    }
    SortDraws(d->items, 0, 255, d->less);
    return d->items[100].mesh + (d->items[7].key << 32);
}

// ---- script machine: one function per opcode, as Blueprint does ----
struct Frame {
    const u8* code;
    s32* locals;
    void (*const* natives)(Frame&, s32*);
    u32 steps;
};
WORK_NOINLINE void Step(Frame& f, s32* out) {
    ++f.steps;
    const u8 op = *f.code++;
    f.natives[op](f, out);
}
void OpConst(Frame& f, s32* out) {
    s32 v;
    __builtin_memcpy(&v, f.code, 4);
    f.code += 4;
    *out = v;
}
void OpLocal(Frame& f, s32* out) { *out = f.locals[*f.code++]; }
void OpAdd(Frame& f, s32* out) {
    s32 a = 0, b = 0;
    Step(f, &a), Step(f, &b);
    *out = static_cast<s32>(static_cast<u32>(a) + static_cast<u32>(b));
}
void OpXor(Frame& f, s32* out) {
    s32 a = 0, b = 0;
    Step(f, &a), Step(f, &b);
    *out = a ^ static_cast<s32>(static_cast<u32>(b) << 3);
}
void OpLess(Frame& f, s32* out) {
    s32 a = 0, b = 0;
    Step(f, &a), Step(f, &b);
    *out = a < b;
}
void OpLet(Frame& f, s32*) {
    s32* to = &f.locals[*f.code++];
    Step(f, to);
}
void OpJumpIf(Frame& f, s32*) {
    s32 c = 0;
    const s32 by = static_cast<signed char>(*f.code++);
    const u8* from = f.code - 2;
    Step(f, &c);
    if (c) f.code = from + by;
}
struct Script {
    void (*natives[8])(Frame&, s32*);
    u8 code[64];
    s32 locals[8];
};
void InitScript(Heap& h) {
    Script* s = h.As<Script>();
    void (*const ops[8])(Frame&, s32*) = {OpConst, OpLocal, OpAdd, OpXor, OpLess, OpLet, OpJumpIf, OpConst};
    for (int i = 0; i < 8; ++i) s->natives[i] = ops[i];
    // x0 = 0; do { x1 = (x1 + x0) ^ (17 << 3); x0 = x0 + 1; } while (x0 < 40)
    const u8 code[] = {5, 0, 0, 0, 0, 0, 0, 5, 1, 3, 2, 1, 1, 1, 0, 0, 17, 0, 0, 0, 5, 0, 2, 1, 0, 0, 1, 0, 0, 0, 6, 233, 4, 1, 0, 0, 40, 0, 0, 0, 255};
    for (u32 i = 0; i < sizeof(code); ++i) s->code[i] = code[i];
}
u64 RunScript(Heap& h) {
    Script* s = h.As<Script>();
    Frame f{s->code, s->locals, s->natives, 0};
    while (*f.code != 255) Step(f, nullptr);
    return static_cast<u32>(s->locals[1]) + (u64{f.steps} << 32);
}

// ---- managed objects: null and range checks, reference counts ----
struct Object {
    s32 refs;
    s32 value;
    struct List* children;
};
struct List {
    s32 refs;
    u32 count;
    Object* items[8];
};
struct Managed {
    Object objects[200];
    List lists[50];
    u32 errors, turn;
};
WORK_NOINLINE void Throw(Managed* m) { ++m->errors; }
WORK_NOINLINE Object* Retain(Object* o) {
    if (o) __atomic_fetch_add(&o->refs, 1, __ATOMIC_RELAXED);
    return o;
}
WORK_NOINLINE void Release(Object* o) {
    if (o && __atomic_fetch_sub(&o->refs, 1, __ATOMIC_ACQ_REL) == 1) o->value = 0;
}
WORK_NOINLINE Object* ItemAt(Managed* m, List* l, u32 i) {
    if (!l || i >= l->count) {
        Throw(m);
        return nullptr;
    }
    return l->items[i];
}
void InitManaged(Heap& h) {
    Managed* m = h.As<Managed>();
    for (Object& o : m->objects) o = {1, static_cast<s32>(h.Next() & 0xFFF), h.Next() % 3 ? &m->lists[h.Next() % 50] : nullptr};
    for (List& l : m->lists) {
        l.count = 1 + h.Next() % 8;
        for (Object*& i : l.items) i = &m->objects[h.Next() % 200];
    }
}
u64 RunManaged(Heap& h) {
    Managed* m = h.As<Managed>();
    ++m->turn;
    s64 sum = 0;
    for (u32 k = 0; k < 50; ++k) {
        Object* o = Retain(ItemAt(m, &m->lists[k], (m->turn + k) & 7));
        if (!o) continue;
        if (Object* c = Retain(ItemAt(m, o->children, k & 3))) {
            sum += c->value;
            Release(c);
        }
        o->value ^= static_cast<s32>(sum & 15);
        Release(o);
    }
    return static_cast<u64>(sum) + (u64{m->errors} << 32);
}

// ---- boxes against the planes of a view ----
struct Scene {
    f4 center[256], extent[256], planes[6];
    u8 visible[256];
    u32 turn;
};
WORK_NOINLINE float Sum(f4 v) {
    const f4 s = v + __builtin_shufflevector(v, v, 1, 0, 3, 2);
    return s[0] + s[2];
}
WORK_NOINLINE int TestBox(const f4* planes, f4 center, f4 extent) {
    int inside = 0;
    for (int i = 0; i < 6; ++i) {
        const f4 n = planes[i];
        const float d = Sum(n * center), r = __builtin_fabsf(n[0]) * extent[0] + __builtin_fabsf(n[1]) * extent[1] + __builtin_fabsf(n[2]) * extent[2];
        if (d + r < 0.0f) return -1;
        inside += d - r >= 0.0f;
    }
    return inside;
}
void InitScene(Heap& h) {
    Scene* s = h.As<Scene>();
    for (int i = 0; i < 256; ++i) {
        s->center[i] = {h.Real(-50, 50), h.Real(-50, 50), h.Real(-50, 50), 1};
        s->extent[i] = {h.Real(1, 9), h.Real(1, 9), h.Real(1, 9), 0};
    }
    for (int i = 0; i < 6; ++i) s->planes[i] = {i / 2 == 0 ? 1.0f - 2.0f * (i & 1) : 0.1f, i / 2 == 1 ? 1.0f - 2.0f * (i & 1) : 0.0f, i / 2 == 2 ? 1.0f - 2.0f * (i & 1) : 0.0f, 35.0f};
}
u64 RunScene(Heap& h) {
    Scene* s = h.As<Scene>();
    s->planes[s->turn++ % 6][3] += 0.125f;
    u64 n = 0;
    for (int i = 0; i < 256; ++i) {
        const int r = TestBox(s->planes, s->center[i], s->extent[i]);
        s->visible[i] = r >= 0;
        n = n * 3 + static_cast<u64>(static_cast<s64>(r));
    }
    return n;
}

// ---- animation: quaternions blended in scalar code, with a sine made of a polynomial ----
struct Quat {
    float x, y, z, w;
};
struct Clips {
    Quat a[64], b[64], out[64];
    float time;
};
WORK_NOINLINE float Sine(float x) {
    const float k = __builtin_floorf(x * 0.15915494f + 0.5f);
    x -= k * 6.2831853f;
    if (x > 1.5707964f) x = 3.1415927f - x;
    else if (x < -1.5707964f) x = -3.1415927f - x;
    const float s = x * x;
    return x * (1.0f + s * (-0.16666667f + s * (0.008333331f + s * -0.00019840874f)));
}
WORK_NOINLINE float ArcCosine(float x) {
    const bool negative = x < 0;
    if (negative) x = -x;
    const float r = (((-0.0187293f * x + 0.0742610f) * x - 0.2121144f) * x + 1.5707288f) * __builtin_sqrtf(1.0f - x);
    return negative ? 3.1415927f - r : r;
}
WORK_NOINLINE Quat Slerp(const Quat& a, const Quat& b, float t) {
    float c = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w, sign = 1.0f;
    if (c < 0) c = -c, sign = -1.0f;
    float ka = 1.0f - t, kb = t;
    if (c < 0.9995f) {
        const float angle = ArcCosine(c), s = 1.0f / Sine(angle);
        ka = Sine(angle * ka) * s;
        kb = Sine(angle * kb) * s;
    }
    kb *= sign;
    return {a.x * ka + b.x * kb, a.y * ka + b.y * kb, a.z * ka + b.z * kb, a.w * ka + b.w * kb};
}
void InitClips(Heap& h) {
    Clips* c = h.As<Clips>();
    Quat* const sets[2] = {c->a, c->b};
    for (Quat* set : sets) {
        for (int i = 0; i < 64; ++i) {
            Quat q{h.Real(-1, 1), h.Real(-1, 1), h.Real(-1, 1), h.Real(.1f, 1)};
            const float n = 1.0f / __builtin_sqrtf(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
            set[i] = {q.x * n, q.y * n, q.z * n, q.w * n};
        }
    }
}
u64 RunClips(Heap& h) {
    Clips* c = h.As<Clips>();
    c->time = c->time > 0.9f ? 0.05f : c->time + 0.0625f;
    for (int i = 0; i < 64; ++i) c->out[i] = Slerp(c->a[i], c->b[i], c->time);
    return Bits(c->out[9].x) ^ u64{Bits(c->out[44].w)} << 32;
}

// ---- small block allocator, called through the interface of the engine ----
struct Pool {
    struct Free {
        Free* next;
    }* lists[8];
    u64 used;
    u32 live;
    u32 seed;
    void* slots[128];
    u8 slot_kind[128];
    alignas(64) u8 arena[180000];
};
WORK_NOINLINE u32 KindOf(u64 size) {
    return size <= 16 ? 0 : 28 - static_cast<u32>(__builtin_clz(static_cast<u32>(size - 1)));
}
WORK_NOINLINE void* Grow(Pool* p, u32 kind) {
    const u64 size = 16ull << kind;
    if (p->used + size > sizeof(p->arena)) return nullptr;
    void* at = p->arena + p->used;
    p->used += size;
    return at;
}
WORK_NOINLINE void* Allocate(Pool* p, u64 size) {
    const u32 kind = KindOf(size);
    if (kind >= 8) return nullptr;
    ++p->live;
    if (Pool::Free* f = p->lists[kind]) {
        p->lists[kind] = f->next;
        return f;
    }
    return Grow(p, kind);
}
WORK_NOINLINE void Deallocate(Pool* p, void* at, u64 size) {
    if (!at) return;
    const u32 kind = KindOf(size);
    Pool::Free* f = static_cast<Pool::Free*>(at);
    f->next = p->lists[kind];
    p->lists[kind] = f;
    --p->live;
}
void InitPool(Heap& h) { h.As<Pool>()->seed = 3; }
u64 RunPool(Heap& h) {
    Pool* p = h.As<Pool>();
    for (int k = 0; k < 128; ++k) {
        p->seed = p->seed * 1664525u + 1013904223u;
        const u32 slot = p->seed >> 25, size = 8 + (p->seed >> 9 & 255);
        if (p->slots[slot]) {
            Deallocate(p, p->slots[slot], 16ull << p->slot_kind[slot]);
            p->slots[slot] = nullptr;
        } else {
            p->slots[slot] = Allocate(p, size);
            p->slot_kind[slot] = static_cast<u8>(KindOf(size));
        }
    }
    return p->live + (p->used << 32);
}

// ---- text built a character at a time in a checked buffer ----
struct Text {
    char data[4096];
    u32 size, turn;
};
WORK_NOINLINE bool Append(Text* t, char c) {
    if (t->size + 1 >= sizeof(t->data)) return false;
    t->data[t->size++] = c;
    return true;
}
WORK_NOINLINE void AppendText(Text* t, const char* s) {
    while (*s && Append(t, *s)) ++s;
}
WORK_NOINLINE void AppendNumber(Text* t, u32 v) {
    char digits[12];
    int n = 0;
    do digits[n++] = static_cast<char>('0' + v % 10), v /= 10;
    while (v);
    while (n) Append(t, digits[--n]);
}
void InitText(Heap&) {}
u64 RunText(Heap& h) {
    Text* t = h.As<Text>();
    t->size = 0;
    ++t->turn;
    for (u32 i = 0; i < 24; ++i) {
        AppendText(t, i & 1 ? "Score=" : "Player ");
        AppendNumber(t, (t->turn * 7919u + i * 104729u) >> (i & 15));
        Append(t, ',');
    }
    return HashText(t->data, t->size);
}

// ---- rays through a tree of boxes, with a stack ----
struct Tree {
    struct Node {
        float lo[3], hi[3];
        s32 left, right;
    } nodes[255];
    u32 turn;
};
WORK_NOINLINE bool HitBox(const Tree::Node& n, const float* from, const float* inverse, float far) {
    float t0 = 0.0f, t1 = far;
    for (int i = 0; i < 3; ++i) {
        float a = (n.lo[i] - from[i]) * inverse[i], b = (n.hi[i] - from[i]) * inverse[i];
        if (a > b) {
            const float t = a;
            a = b, b = t;
        }
        if (a > t0) t0 = a;
        if (b < t1) t1 = b;
    }
    return t0 <= t1;
}
void InitTree(Heap& h) {
    Tree* t = h.As<Tree>();
    for (int i = 254; i >= 0; --i) {
        Tree::Node& n = t->nodes[i];
        if (i >= 127) {
            for (int k = 0; k < 3; ++k) n.lo[k] = h.Real(-20, 20), n.hi[k] = n.lo[k] + h.Real(1, 6);
            n.left = n.right = -1;
            continue;
        }
        n.left = 2 * i + 1, n.right = 2 * i + 2;
        const Tree::Node &a = t->nodes[n.left], &b = t->nodes[n.right];
        for (int k = 0; k < 3; ++k) n.lo[k] = a.lo[k] < b.lo[k] ? a.lo[k] : b.lo[k], n.hi[k] = a.hi[k] > b.hi[k] ? a.hi[k] : b.hi[k];
    }
}
u64 RunTree(Heap& h) {
    Tree* t = h.As<Tree>();
    const float angle = static_cast<float>(++t->turn & 255);
    const float from[3] = {-30.0f, angle * 0.1f - 12.0f, 3.0f}, inverse[3] = {1.0f, 1.0f / (angle * 0.002f - 0.2503f), 4.0f};
    s32 stack[32];
    int top = 0;
    u32 hits = 0, visits = 0;
    stack[top++] = 0;
    while (top) {
        const Tree::Node& n = t->nodes[stack[--top]];
        ++visits;
        if (!HitBox(n, from, inverse, 100.0f)) continue;
        if (n.left < 0) ++hits;
        else stack[top++] = n.left, stack[top++] = n.right;
    }
    return hits + (u64{visits} << 32);
}

// ---- particles in separate arrays, vectorized by the compilers ----
struct Particles {
    float x[512], y[512], vx[512], vy[512], life[512];
};
WORK_NOINLINE void Advance(float* __restrict at, const float* __restrict speed, float dt, u32 n) {
    for (u32 i = 0; i < n; ++i) at[i] += speed[i] * dt;
}
void InitParticles(Heap& h) {
    Particles* p = h.As<Particles>();
    for (int i = 0; i < 512; ++i) p->x[i] = h.Real(-9, 9), p->y[i] = h.Real(0, 9), p->vx[i] = h.Real(-1, 1), p->vy[i] = h.Real(-1, 1), p->life[i] = h.Real(0, 2);
}
u64 RunParticles(Heap& h) {
    Particles* p = h.As<Particles>();
    Advance(p->x, p->vx, 0.016f, 512);
    Advance(p->y, p->vy, 0.016f, 512);
    u32 reborn = 0;
    for (int i = 0; i < 512; ++i) {
        p->vy[i] -= 0.15f;
        if ((p->life[i] -= 0.016f) < 0.0f) p->life[i] = 2.0f, p->y[i] = 0.0f, p->vy[i] = 1.0f, ++reborn;
    }
    return Bits(p->x[17]) ^ u64{reborn} << 40 ^ u64{Bits(p->y[300])} << 8;
}

#define WORK_CASE(name)                          \
    u64 Case##name(Heap* h) {                    \
        if (!h->ready) {                         \
            h->ready = 1;                        \
            h->seed = 12345;                     \
            Init##name(*h);                      \
        }                                        \
        return Run##name(*h);                    \
    }
WORK_LIST(WORK_CASE)
#undef WORK_CASE

}  // namespace Work

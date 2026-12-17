/* SPDX-License-Identifier: GPL-3.0-or-later
 * Bounded G6SB mixer survey for PPSA38500 01.002.001.
 * Only slot records, routing descriptors and reference counts leave the probe.
 */
enum {
    VOICE_SIZE = 0x600,
    BUS_SIZE = 0x820,
    SEND_SIZE = 0x90,
    MAX_VOICES = 256,
    MAX_BUSES = 256,
    MAX_SENDS = 24,
    MAP_COUNT = 4096
};
typedef struct {
    uint32_t used, capacity;
    uintptr_t data;
} MixerArray;
typedef struct {
    MixerArray bus, voice;
} Mixer;
typedef struct {
    uint16_t outgoing[16];
    uint32_t count, index, tag, pending, refs;
    bool loaded;
} Node;
typedef struct {
    Mixer m;
    uint8_t voices[MAX_VOICES][VOICE_SIZE];
    uint8_t edges[MAP_COUNT][32];
    Node nodes[MAX_BUSES];
} Graph;
_Static_assert(sizeof(Mixer) == 32, "mixer array descriptors");

static uint16_t u16(const uint8_t *p) {
    uint16_t x;
    memcpy(&x, p, 2);
    return x;
}

static bool mixer_layout(uint32_t *manager, uint32_t *edges) {
    /* Independent manager and handle table references in the send writer and reader. */
    static const struct {
        uint32_t site;
        uint8_t prefix[3];
    } anchors[] = {{0xaf1e6e, {0x48, 0x8b, 0x05}},
                   {0x838434a, {0x48, 0x8b, 0x15}},
                   {0xaf1eb4, {0x4c, 0x8d, 0x0d}},
                   {0x838437a, {0x48, 0x8d, 0x05}}};
    uint32_t r[4];
    for (unsigned i = 0; i < COUNT(anchors); i++) {
        uint8_t op[7];
        if (!read_at(base + anchors[i].site, op, sizeof(op)) || memcmp(op, anchors[i].prefix, 3))
            return false;
        r[i] = anchors[i].site + 7 + u32(op + 3);
    }
    if (r[0] != r[1] || r[2] != r[3] || r[0] != 0xe7bb860 || r[2] != 0xdcfa530)
        return false;
    *manager = r[0];
    *edges = r[2] + 0x10000;
    /* Check the voice link, bus reference lifecycle, bus stride and fan-out. */
    static const struct {
        uint32_t rva;
        uint8_t bytes[7];
    } checks[] = {
        {0xadc27c, {0x0f, 0xbf, 0x8f, 0xf8, 0x05, 0, 0}},  {0x83829b3, {0x0f, 0xbf, 0x8f, 0xf8, 0x05, 0, 0}},
        {0x1856ba1, {0x49, 0x69, 0xcd, 0x20, 0x08, 0, 0}}, {0x1856bac, {0xff, 0x84, 0x08, 0xe0, 0x07, 0, 0}},
        {0x7b8381, {0x48, 0x69, 0xc0, 0x20, 0x08, 0, 0}},  {0x7b838c, {0xff, 0x8c, 0x01, 0xe0, 0x07, 0, 0}},
        {0xada014, {0x45, 0x8b, 0x90, 0xcc, 0x07, 0, 0}},  {0x8384333, {0x41, 0x8b, 0x80, 0x34, 0x02, 0, 0}}};
    for (unsigned i = 0; i < COUNT(checks); ++i) {
        uint8_t op[7];
        if (!read_at(base + checks[i].rva, op, sizeof(op)) || memcmp(op, checks[i].bytes, sizeof(op))) {
            printf("mixer mismatch rva=%#x\n", checks[i].rva);
            return false;
        }
    }
    printf("mixer_rva=%#x edge_rva=%#x signatures=%zu\n", *manager, *edges, COUNT(anchors) + COUNT(checks));
    return true;
}

static bool graph_snapshot(Graph *g, unsigned window) {
    static uint32_t manager_rva, edges_rva;
    static uintptr_t owner;
    if (window == 1 && !mixer_layout(&manager_rva, &edges_rva))
        return false;
    uintptr_t ptr;
    if (!read_at(base + manager_rva, &ptr, sizeof(ptr)) || !pointer(ptr) || (owner && ptr != owner))
        return false;
    owner = ptr;
    Mixer m;
    if (!read_at(ptr + 0x10, &m, sizeof(m)) || !pointer(m.bus.data) || !pointer(m.voice.data) ||
        !m.voice.capacity || m.voice.capacity > MAX_VOICES || !m.bus.capacity || m.bus.capacity > MAX_BUSES ||
        (window > 1 && (m.voice.data != g->m.voice.data || m.bus.data != g->m.bus.data)))
        return false;
    g->m = m;
    if (window == 1)
        printf("manager=%#" PRIxPTR " voices=%#" PRIxPTR " nvoice=%u buses=%#" PRIxPTR " nbus=%u\n", ptr,
               m.voice.data, m.voice.capacity, m.bus.data, m.bus.capacity);
    memset(g->nodes, 0, sizeof(g->nodes));
    for (unsigned i = 0; i < m.voice.capacity; i += 32) {
        unsigned left = m.voice.capacity - i;
        if (!read_at(m.voice.data + i * VOICE_SIZE, g->voices[i], VOICE_SIZE * (left < 32 ? left : 32)))
            return false;
    }
    return read_at(base + edges_rva, g->edges, sizeof(g->edges));
}

/* Collapse parallel L/R sends only when all outgoing edges have one destination.
 * A negative result represents a terminal node, a split, or a stale link. */
static int next_bus(Graph *g, int index) {
    if (index < 0 || (unsigned)index >= g->m.bus.capacity)
        return -1;
    Node *n = &g->nodes[index];
    if (!n->loaded) {
        uintptr_t addr = g->m.bus.data + (unsigned)index * BUS_SIZE;
        uint8_t fields[24];
        if (!read_at(addr + 0x7cc, fields, sizeof(fields)) ||
            !read_at(addr + 0x4e8, n->outgoing, sizeof(n->outgoing)))
            return -2;
        n->count = u32(fields);
        n->index = u32(fields + 8);
        n->tag = u32(fields + 12);
        n->pending = u32(fields + 16);
        n->refs = u32(fields + 20);
        if (n->count > 16 || n->index != (unsigned)index)
            return -2;
        n->loaded = true;
    }
    int dest = -1;
    for (unsigned i = 0; i < n->count; i++) {
        unsigned k = n->outgoing[i];
        if (k >= MAP_COUNT)
            return -2;
        const uint8_t *e = g->edges[k];
        if (u16(e + 24) != index || e[26] >= g->m.bus.capacity || (e[27] & 128))
            return -2;
        if (dest >= 0 && dest != e[26])
            return -3;
        dest = e[26];
    }
    return dest;
}

static void dump_wave(const uint8_t *p) {
    static const char hex[] = "0123456789abcdef";
    char out[WAVE_STRIDE * 2 + 1];
    for (size_t i = 0; i < WAVE_STRIDE; ++i) {
        out[2 * i] = hex[p[i] >> 4];
        out[2 * i + 1] = hex[p[i] & 15];
    }
    out[WAVE_STRIDE * 2] = 0;
    printf("wave=%s\n", out);
}

static unsigned trace_voice(Graph *g, unsigned j, const uint8_t *obj, unsigned slot) {
    const uint8_t *v = g->voices[j];
    unsigned ch = u16(v + 0x5fa), output = u32(v + 0x5f4), state = u32(v + 0x5b0), count = u32(v + 0x234);
    uintptr_t sends;
    memcpy(&sends, v + 0x240, 8);
    bool linked = ch < 2 && output < 0xffff && output == u16(obj + 8 + ch * 2) && state == 1;
    printf("voice=%u channel=%u output=%u state=%u count=%u linked=%u\n", j, ch, output, state, count,
           linked);
    if (!linked || !count)
        return 0;
    if (count > MAX_SENDS || !pointer(sends))
        return 1;
    uint8_t block[SEND_SIZE * MAX_SENDS], check[8];
    uintptr_t addr = g->m.voice.data + j * VOICE_SIZE;
    if (!read_at(sends, block, count * SEND_SIZE) || !read_at(addr + 0x5f4, check, 8) ||
        memcmp(check, v + 0x5f4, 8) || u16(check + 4) != slot)
        return 1;
    unsigned unstable = 0;
    for (unsigned z = 0; z < count; ++z) {
        const uint8_t *send = block + z * SEND_SIZE;
        unsigned key = u16(send + 0x80) & 0x7fff;
        if (key >= MAP_COUNT) {
            ++unstable;
            continue;
        }
        const uint8_t *edge = g->edges[key];
        int dst = edge[26];
        if (!(edge[27] & 128) || u16(edge + 24) != j || (unsigned)dst >= g->m.bus.capacity) {
            ++unstable;
            continue;
        }
        int mid = next_bus(g, dst), end = next_bus(g, mid);
        if (end >= 0)
            (void)next_bus(g, end);
        Node *d = &g->nodes[dst], *m = mid >= 0 ? &g->nodes[mid] : NULL,
             *e = end >= 0 ? &g->nodes[end] : NULL;
        bool path =
            m && e && d->loaded && m->loaded && e->loaded && d->count == 2 && m->count == 1 && !e->count;
        /* The first 16 coefficients and their previous values are adjacent.
         * Report peak absolute coefficient bits, without accessing sample buffers. */
        unsigned peak = 0;
        for (unsigned o = 0; o < 0x40; o += 4) {
            unsigned bits = u32(send + o) & 0x7fffffff;
            if (bits > peak)
                peak = bits;
        }
        printf("send=%u edge=%u packed=%#x peak_bits=%#x bus=%d mid=%d end=%d path=%d"
               " refs=%u/%u/%u tag=%#x pending=%u\n",
               z, key, u32(edge + 24), peak, dst, mid, end, path, d->refs, m ? m->refs : 0, e ? e->refs : 0,
               d->tag, d->pending);
    }
    return unstable;
}
static bool report(const Layout *l, const Frame *a, const Frame *b, unsigned window) {
    if (b->us <= a->us)
        return false;
    uint64_t dt = b->us - a->us;
    unsigned n = 0, changed = 0;

    static Graph graph;
    if (!graph_snapshot(&graph, window))
        return false;
    unsigned unstable = 0;
    printf("window=%u dt_us=%" PRIu64 "\n", window, dt);
    for (unsigned i = 0; i < N; i++) {
        Pair p = b->pair[i];
        if (!active(b, i) || !assigned(p))
            continue;
        const Bank *bank = b->banks + p.bank, *prev = a->banks + p.bank;
        uint32_t entry;
        unsigned mode;
        if (!bank->ok || !key(bank, p, &mode, &entry))
            continue;
        Cursor x = a->r.cursor[i], y = b->r.cursor[i];
        bool same = active(a, i) && a->pair[i].bank == p.bank && a->pair[i].index == p.index &&
                    x.total == y.total && x.format == y.format && prev->ok &&
                    prev->resource == bank->resource && prev->directory == bank->directory &&
                    !memcmp(prev->h, bank->h, sizeof(bank->h));
        unsigned speed = sps(y);
        uint64_t expected = ((uint64_t)speed * dt + 500000) / 1000000;
        unsigned delta = same && valid(x) && valid(y) && y.current > x.current ? y.current - x.current : 0;
        bool on = delta && dt >= 240000 && dt <= 300000 && 10ull * delta >= 9 * expected &&
                  10ull * delta <= 11 * expected;
        uint8_t obj[WAVE_STRIDE];
        if (!read_at(l->pool.objects + i * WAVE_STRIDE, obj, sizeof(obj)))
            return false;
        if (memcmp(obj + PAIR_OFFSET, &p, sizeof(p)) || !same_slot(l, i, p, bank)) {
            ++changed;
            continue;
        }
        printf("slot=%u bank=%u index=%u mode=%u id=%#x total=%u from=%u to=%u unk=%#x fmt=%#x"
               " dur=%" PRIu64 " pos=%" PRIu64 " valid=%d same=%d timed=%d\n",
               i, p.bank, p.index, mode, entry & ID_MASK, y.total, x.current, y.current, y.unknown, y.format,
               speed && y.total != UINT32_MAX ? ms(y.total, speed) : 0,
               speed && y.current != UINT32_MAX ? ms(y.current, speed) : 0, valid(y), same, on);
        dump_wave(obj);

        for (unsigned j = 0; j < graph.m.voice.capacity; j++) {
            if (u16(graph.voices[j] + 0x5f8) == i)
                unstable += trace_voice(&graph, j, obj, i);
        }
        ++n;
    }
    printf("captured=%u changed=%u unresolved_sends=%u\n", n, changed, unstable);
    return true;
}

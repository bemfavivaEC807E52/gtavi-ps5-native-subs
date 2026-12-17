// rage_tracker.cpp - see rage_tracker.h.
//
// Reader predicates follow probe/ps5_wave_probe.c (cursor validity, ADAT keys, identity re-check) and probe/audible.inc
// (voice -> send -> bus chain); the selection follows tools/check_audible.py (classify, select_media).
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include "rage_tracker.h"

#include <string.h>

namespace subs
{
namespace
{

constexpr uint32_t kAdat = 0x54414441u, kSpeech = 0xFF020001u, kStem = 0xFF250001u, kIdMask = 0x1FFFFFFFu;
constexpr uint32_t kPairOffset = 0x68u, kCursorGap = 0x23A8u, kPoolInRegion = 0x73D0u;
constexpr uint64_t kDtMinUs = 50000u, kDtMaxUs = 400000u; // the reader's cadence is ~100-125 ms

inline uint16_t u16(const uint8_t *p)
{
    uint16_t v;
    memcpy(&v, p, 2);
    return v;
}
inline uint32_t u32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}
inline uint64_t u64(const uint8_t *p)
{
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}

struct Cursor
{
    uint32_t total, current, unknown, format;
};

inline uint32_t sps(uint32_t format)
{
    return (format & 0xFFFFu) * ((format >> 16) & 3u);
}

inline bool cursor_valid(uint32_t total, uint32_t current, uint32_t format)
{
    const uint32_t channels = (format >> 16) & 3u;
    return (format & 0x80000u) && (format & 0xFFFFu) >= 8000u && channels && channels <= 2u && total &&
           total != UINT32_MAX && current != UINT32_MAX && (uint64_t)current <= (uint64_t)total + sps(format);
}

inline uint32_t ms_of(uint32_t samples, uint32_t speed)
{
    return (uint32_t)(((uint64_t)samples * 1000u + speed / 2u) / speed);
}

} // namespace

// ---------------------------------------------------------------------------------------------------------------------
// RageReader

bool RageReader::rd(uint64_t va, void *dst, uint32_t n)
{
    st_.reads++;
    if (va < lay_.base || va > UINT64_C(0x7FFFFFFFFFFF) - n || !mem_.get(va, dst, n))
    {
        st_.read_failures++;
        return false;
    }
    return true;
}

static inline bool plausible(uint64_t base, uint64_t p)
{
    return p >= base && p < UINT64_C(0x800000000000) && !(p & 7u);
}

bool RageReader::init(const GameMem &mem, const RageLayout &lay)
{
    mem_ = mem, lay_ = lay, ready_ = false;
    if (!lay.base || !mem.read)
        return false;
    // the region the reader copies each pass must be the probes' layout: mask, cursors at +0x23A8, pool at +0x73D0
    if (lay.cursors != lay.active_mask + kCursorGap || lay.wave_pool != lay.active_mask + kPoolInRegion)
        return false;
    uint8_t pool[16];
    uint64_t banks = 0;
    if (!rd(lay.base + lay.wave_pool, pool, 16) || !rd(lay.base + lay.bank_pool, &banks, 8))
        return false;
    objects_ = u64(pool);
    if (u32(pool + 8) != kWaveSlots || u32(pool + 12) != kWaveStride || !plausible(lay.base, objects_) ||
        !plausible(lay.base, banks))
        return false;
    banks_ = banks;
    memset(prev_, 0, sizeof(prev_));
    memset(bank_, 0, sizeof(bank_));
    memset(nodes_, 0, sizeof(nodes_));
    pass_ = 0, prev_us_ = 0, graph_pass_ = 0, pad_pass_ = 0, pad_active_ = false, mixer_ = 0;
    radio_pass_ = 0, radio_group_ = kGroupUnchecked;
    ready_ = true;
    return true;
}

const RageReader::Bank *RageReader::bank(uint32_t slot)
{
    if (slot >= kBankMax)
        return nullptr;
    Bank &b = bank_[slot];
    if (b.pass == pass_)
        return &b;
    b.pass = pass_, b.ok = false;
    if (!rd(banks_ + (uint64_t)slot * kBankStride + 8u, &b.resource, 8) || !plausible(lay_.base, b.resource) ||
        !rd(b.resource + 0x30u, &b.directory, 8) || !plausible(lay_.base, b.directory) ||
        !rd(b.directory, b.h, 16) || b.h[0] != kAdat)
        return &b;
    memset(b.h + 4, 0, 48);
    if (b.h[1] == kStem && (b.h[3] == 64u || b.h[3] == 72u) && !rd(b.directory + 16u, b.h + 4, 48))
        return &b;
    b.ok = true;
    return &b;
}

uint32_t RageReader::snapshot(uint64_t now_us, WaveObs *obs, uint32_t max_obs)
{
    if (!ready_)
        return 0;
    pass_++;
    if (pass_ == 0u)
        pass_ = 1u;
    st_.passes++;
    st_.active = st_.assigned = st_.adat = st_.keys = st_.timed = st_.changed = st_.unsupported = 0;
    if (mem_.begin_pass)
        mem_.begin_pass(mem_.ctx);
    uint64_t banks = 0;
    if (!rd(lay_.base + lay_.bank_pool, &banks, 8) || !plausible(lay_.base, banks) ||
        !rd(lay_.base + lay_.active_mask, region_, sizeof(region_)))
    {
        st_.layout_failures++;
        return 0;
    }
    if (u64(region_ + kPoolInRegion) != objects_ || u32(region_ + kPoolInRegion + 8) != kWaveSlots ||
        u32(region_ + kPoolInRegion + 12) != kWaveStride)
    {
        st_.layout_failures++;
        return 0;
    }
    if (banks != banks_) // the bank array moved: nothing cached from it stays valid
    {
        banks_ = banks;
        memset(bank_, 0, sizeof(bank_));
        memset(prev_, 0, sizeof(prev_));
    }
    const uint64_t dt = prev_us_ && now_us > prev_us_ ? now_us - prev_us_ : 0;
    uint32_t n = 0;
    for (uint32_t i = 0; i < kWaveSlots; i++)
    {
        Prev &pv = prev_[i];
        if (!((region_[i >> 3] >> (i & 7u)) & 1u))
        {
            pv.valid = false;
            continue;
        }
        st_.active++;
        uint16_t pair[2];
        const uint64_t pair_va = objects_ + (uint64_t)i * kWaveStride + kPairOffset;
        if (!rd(pair_va, pair, 4) || pair[0] >= kBankMax || pair[1] == 0xFFFFu)
        {
            pv.valid = false;
            continue;
        }
        st_.assigned++;
        const Bank *bk = bank(pair[0]);
        if (!bk || !bk->ok)
        {
            pv.valid = false;
            continue;
        }
        st_.adat++;
        const uint32_t *h = bk->h;
        uint8_t mode = 0;
        uint32_t entry = 0;
        bool ok = pair[1] < h[2];
        if (ok && h[1] == kSpeech)
            mode = G6SB_MODE_SPEECH, ok = rd(bk->directory + 16u + 4u * (uint64_t)pair[1], &entry, 4);
        else if (ok && h[1] == kStem && (h[3] == 64u || h[3] == 72u) && h[11] >> 24 == 0x48u && h[13] >> 24 == 0x55u)
            mode = G6SB_MODE_STEM, entry = h[9];
        else
            ok = false;
        if (!ok || !(entry & kIdMask))
        {
            st_.unsupported++;
            pv.valid = false;
            continue;
        }
        // the identity again, after the key read (probe same_slot): pair, chain, directory header, active bit
        {
            uint16_t q[2];
            uint64_t res = 0, dir = 0;
            uint32_t hh[4];
            uint8_t m = 0;
            if (!rd(pair_va, q, 4) || q[0] != pair[0] || q[1] != pair[1] ||
                !rd(banks_ + (uint64_t)pair[0] * kBankStride + 8u, &res, 8) || res != bk->resource ||
                !rd(res + 0x30u, &dir, 8) || dir != bk->directory || !rd(dir, hh, 16) || memcmp(hh, h, 16) != 0 ||
                !rd(lay_.base + lay_.active_mask + (i >> 3), &m, 1) || !((m >> (i & 7u)) & 1u))
            {
                st_.changed++;
                pv.valid = false;
                continue;
            }
        }
        st_.keys++;
        Cursor y;
        memcpy(&y, region_ + kCursorGap + 16u * i, sizeof(y));
        const bool same = pv.valid && pv.bank == pair[0] && pv.index == pair[1] && pv.total == y.total &&
                          pv.format == y.format && pv.resource == bk->resource && pv.directory == bk->directory &&
                          memcmp(pv.h, h, sizeof(pv.h)) == 0;
        const bool live = cursor_valid(y.total, y.current, y.format);
        const bool forward = same && live && cursor_valid(pv.total, pv.current, pv.format) && y.current > pv.current;
        const uint32_t speed = sps(y.format);
        const uint64_t expected = ((uint64_t)speed * dt + 500000u) / 1000000u;
        const uint32_t delta = forward ? y.current - pv.current : 0u;
        const bool timed = forward && dt >= kDtMinUs && dt <= kDtMaxUs && 10ull * delta >= 9ull * expected &&
                           10ull * delta <= 11ull * expected;
        st_.timed += timed;
        if (n < max_obs)
        {
            WaveObs &o = obs[n++];
            o.slot = (uint16_t)i;
            o.mode = mode;
            o.stream_id = entry & kIdMask;
            o.stream_index = mode == G6SB_MODE_SPEECH ? (int32_t)pair[1] : 0;
            o.total = y.total, o.from = pv.valid ? pv.current : 0u, o.to = y.current, o.format = y.format;
            const bool known = speed && y.total && y.total != UINT32_MAX;
            o.duration_ms = known ? ms_of(y.total, speed) : 0u;
            o.pos_ms = known && y.current != UINT32_MAX ? ms_of(y.current > y.total ? y.total : y.current, speed) : 0u;
            o.valid = live, o.same = same, o.timed = timed;
            o.nvoices = 0, o.linked_voices = 0, o.group = 0xFFFFu, o.pad_audio = false, o.traced = false;
        }
        pv.valid = true, pv.bank = pair[0], pv.index = pair[1], pv.resource = bk->resource;
        pv.directory = bk->directory;
        memcpy(pv.h, h, sizeof(pv.h));
        pv.total = y.total, pv.format = y.format, pv.current = y.current;
    }
    prev_us_ = now_us;
    return n;
}

bool RageReader::edge(uint32_t k, uint8_t e[32])
{
    return k < kRouteCount && rd(lay_.base + lay_.routes + 32ull * k, e, 32);
}

bool RageReader::load_graph()
{
    if (graph_pass_ == pass_)
        return graph_ok_;
    graph_pass_ = pass_, graph_ok_ = false;
    uint64_t mgr = 0;
    uint8_t m[32];
    if (!rd(lay_.base + lay_.mixer, &mgr, 8) || !plausible(lay_.base, mgr) || !rd(mgr + 0x10u, m, 32))
        return false;
    mixer_ = mgr;
    // two arrays {u32 used, u32 capacity, u64 data}: buses at M+0x10, voices at M+0x20
    nbus_ = u32(m + 4), bus_data_ = u64(m + 8);
    nvoice_ = u32(m + 20), voice_data_ = u64(m + 24);
    if (!plausible(lay_.base, bus_data_) || !plausible(lay_.base, voice_data_) || !nvoice_ || nvoice_ > kVoiceMax ||
        !nbus_ || nbus_ > kBusMax)
        return false;
    for (uint32_t j = 0; j < nvoice_; j++)
    {
        Voice &v = voices_[j];
        uint8_t a[0x50], b[0x14];
        const uint64_t at = voice_data_ + (uint64_t)j * 0x600u;
        v.ok = rd(at + 0x5B0u, a, sizeof(a)) && rd(at + 0x234u, b, sizeof(b));
        if (!v.ok)
            continue;
        v.state = u32(a + 0x00), v.output = u32(a + 0x44), v.slot = u16(a + 0x48), v.channel = u16(a + 0x4A);
        v.count = u32(b + 0x00), v.sends = u64(b + 0x0C);
    }
    for (uint32_t k = 0; k < nbus_; k++)
        nodes_[k].pass = 0;
    graph_ok_ = true;
    return true;
}

// the single destination of a bus (audible.inc next_bus): -1 none or terminal, -2 unreadable or inconsistent, -3 split
int RageReader::next_bus(int index)
{
    if (index < 0 || (uint32_t)index >= nbus_)
        return -1;
    Node &n = nodes_[index];
    if (n.pass != pass_)
    {
        n.pass = pass_, n.loaded = false, n.failed = false;
        const uint64_t at = bus_data_ + (uint64_t)index * 0x820u;
        uint8_t f[24];
        if (!rd(at + 0x7CCu, f, sizeof(f)) || !rd(at + 0x4E8u, n.outgoing, sizeof(n.outgoing)))
            n.failed = true;
        else
        {
            n.count = u32(f), n.index = u32(f + 8), n.refs = u32(f + 20);
            if (n.count > 16u || n.index != (uint32_t)index)
                n.failed = true;
            else
                n.loaded = true;
        }
    }
    if (n.failed)
        return -2;
    int dest = -1;
    for (uint32_t i = 0; i < n.count; i++)
    {
        const uint32_t k = n.outgoing[i];
        uint8_t e[32];
        if (k >= kRouteCount || !edge(k, e) || u16(e + 24) != (uint32_t)index || e[26] >= nbus_ || (e[27] & 128u))
            return -2;
        if (dest >= 0 && dest != e[26])
            return -3;
        dest = e[26];
    }
    return dest;
}

uint16_t RageReader::player_radio_group()
{
    if (!ready_ || !lay_.radio_mgr)
        return kGroupUnchecked;
    if (radio_pass_ == pass_)
        return radio_group_;
    radio_pass_ = pass_;
    radio_group_ = kGroupUnchecked;
    uint64_t mgr = 0;
    uint32_t total = 0, wheel = 0;
    if (!rd(lay_.base + lay_.radio_mgr, &mgr, 8) || !plausible(lay_.base, mgr) || !rd(mgr + 0x840u, &total, 4) ||
        !rd(mgr + 0x964u, &wheel, 4) || total == 0u || total > 512u || wheel == 0u || wheel > 64u)
        return radio_group_;
    uint64_t cur = 0;
    if (!rd(mgr + 0xF68u, &cur, 8))
        return radio_group_;
    if (!cur)
    {
        radio_group_ = kGroupOff;
        return radio_group_;
    }
    uint16_t grp = 0xFFFFu;
    if (!plausible(lay_.base, cur) || !rd(cur + 0x08u, &grp, 2) || grp == kGroupOff || grp == kGroupUnchecked)
    {
        radio_group_ = kGroupOff;
        return radio_group_;
    }
    radio_group_ = grp;
    return radio_group_;
}

bool RageReader::pcm_has_signal(uint64_t pcm_va)
{
    if (!plausible(lay_.base, pcm_va))
        return false;
    uint32_t samples[256];
    if (!rd(pcm_va, samples, sizeof(samples)))
        return false;
    // 0x3A03126F = 0.0005f (~ -66 dBFS): strictly separates live audio from zeroed/silent buffers.
    for (uint32_t i = 0; i < 256u; i++)
    {
        const uint32_t a = samples[i] & 0x7FFFFFFFu;
        if (a >= 0x3A03126Fu && a < 0x7F800000u)
            return true;
    }
    return false;
}

bool RageReader::pad_speaker_active()
{
    if (pad_pass_ == pass_)
        return pad_active_;
    pad_pass_ = pass_;
    pad_active_ = false;
    if (!graph_ok_ || !plausible(lay_.base, mixer_))
        return false;
    // Verify M+0x3CD38 points to the "Pad" submix (JOAAT 0x4A0CAD48) feeding the DualSense speaker port (M+0x3CD48).
    uint64_t pad_bus = 0, hw_buf = 0;
    uint32_t hash = 0, widx = 0;
    if (!rd(mixer_ + 0x3CD38u, &pad_bus, 8) || !plausible(lay_.base, pad_bus) ||
        !rd(pad_bus + 0x810u, &hash, 4) || hash != 0x4A0CAD48u)
        return false;
    if (rd(mixer_ + 0x3CD48u, &hw_buf, 8) && plausible(lay_.base, hw_buf))
    {
        if (!rd(mixer_ + 0x3CD8Cu, &widx, 4) || widx > 4096u)
            widx = 0;
        if (pcm_has_signal(hw_buf + (uint64_t)widx * 4u))
        {
            pad_active_ = true;
            return true;
        }
    }
    uint64_t bus_pcm = 0;
    if (rd(pad_bus + 0x670u, &bus_pcm, 8) && pcm_has_signal(bus_pcm))
        pad_active_ = true;
    return pad_active_;
}

void RageReader::trace(WaveObs &o)
{
    if (o.traced)
        return;
    o.traced = true, o.nvoices = 0, o.linked_voices = 0, o.group = 0xFFFFu, o.pad_audio = false;
    if (!ready_ || !load_graph())
        return;
    uint16_t out[2];
    if (!rd(objects_ + (uint64_t)o.slot * kWaveStride + 8u, out, 4))
        return;
    (void)rd(objects_ + (uint64_t)o.slot * kWaveStride + 0x34u, &o.group, 2);
    for (uint32_t j = 0; j < nvoice_; j++)
    {
        const Voice &v = voices_[j];
        if (!v.ok || v.slot != o.slot)
            continue;
        const bool linked = v.channel < 2u && v.output < 0xFFFFu && v.output == out[v.channel] && v.state == 1u;
        o.linked_voices += linked;
        if (o.nvoices >= WaveObs::kVoices)
            continue;
        VoiceObs &vo = o.voice[o.nvoices++];
        vo.voice = (uint16_t)j, vo.channel = (uint8_t)v.channel, vo.output = (uint16_t)v.output;
        vo.state = v.state, vo.count = v.count, vo.linked = linked, vo.nsends = 0;
        if (!linked || !v.count || v.count > kSendMax || !plausible(lay_.base, v.sends))
            continue;
        uint8_t block[0x90u * kSendMax], check[8];
        const uint64_t at = voice_data_ + (uint64_t)j * 0x600u;
        if (!rd(v.sends, block, 0x90u * v.count) || !rd(at + 0x5F4u, check, 8) || u32(check) != v.output ||
            u16(check + 4) != v.slot || u16(check + 6) != v.channel)
            continue;
        for (uint32_t z = 0; z < v.count; z++)
        {
            const uint8_t *s = block + 0x90u * z;
            const uint32_t key = u16(s + 0x80) & 0x7FFFu;
            uint8_t e[32];
            if (key >= kRouteCount || !edge(key, e))
                continue;
            const int dst = e[26];
            if (!(e[27] & 128u) || u16(e + 24) != j || (uint32_t)dst >= nbus_)
                continue;
            const int mid = next_bus(dst), end = next_bus(mid);
            if (end >= 0)
                (void)next_bus(end);
            const Node &d = nodes_[dst];
            const Node *mn = mid >= 0 ? &nodes_[mid] : nullptr, *en = end >= 0 ? &nodes_[end] : nullptr;
            uint32_t peak = 0;
            for (uint32_t w = 0; w < 0x40u; w += 4u)
            {
                const uint32_t bits = u32(s + w) & 0x7FFFFFFFu;
                if (bits > peak)
                    peak = bits;
            }
            if (vo.nsends >= VoiceObs::kVoiceSends)
                continue;
            SendObs &so = vo.send[vo.nsends++];
            so.edge = (uint16_t)key, so.packed = u32(e + 24), so.peak_bits = peak;
            so.bus = (int16_t)dst, so.mid = (int16_t)mid, so.end = (int16_t)end;
            so.path = mn && en && d.loaded && mn->loaded && en->loaded && d.count == 2u && mn->count == 1u &&
                      en->count == 0u;
            so.refs[0] = d.loaded ? d.refs : 0u, so.refs[1] = mn ? mn->refs : 0u, so.refs[2] = en ? en->refs : 0u;
            // For quieter single-send terminal radio buses (SpchDsp_0..7, e.g. officer radio replies at peak ~0.5),
            // verify live audio on BOTH this bus's PCM buffer and the DualSense hardware output (bus 128 "Pad").
            if (!o.pad_audio && v.count == 1u && mid < 0 && end < 0 && so.refs[0] >= 1u &&
                peak > 0u && peak < 0x3F800000u && pad_speaker_active())
            {
                uint64_t dst_pcm = 0;
                if (rd(bus_data_ + (uint64_t)dst * 0x820u + 0x670u, &dst_pcm, 8) && pcm_has_signal(dst_pcm))
                    o.pad_audio = true;
            }
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// policy

MediaStatus classify_media(const WaveObs &o)
{
    if (!o.timed)
        return MS_UNTIMED;
    const uint32_t channels = (o.format >> 16) & 3u;
    uint32_t good = 0, seen = 0;
    const VoiceObs *g[WaveObs::kVoices];
    for (uint32_t i = 0; i < o.nvoices; i++)
        if (o.voice[i].linked)
        {
            g[good++] = &o.voice[i];
            seen |= 1u << (o.voice[i].channel & 7u);
        }
    if (o.linked_voices != good || good != channels || seen != (1u << channels) - 1u)
        return MS_NO_COMPLETE_VOICE;
    for (uint32_t i = 0; i < good; i++)
        if (g[i]->count != 1u || g[i]->nsends != 1u)
            return MS_NO_SINGLE_SEND;
    for (uint32_t i = 0; i < good; i++)
    {
        const SendObs &s = g[i]->send[0];
        if (!s.path || s.peak_bits == 0u || s.peak_bits >= 0x7F800000u) // finite and positive
            return MS_NO_COMPLETE_PATH;
    }
    const SendObs &r = g[0]->send[0];
    for (uint32_t i = 1; i < good; i++)
    {
        const SendObs &s = g[i]->send[0];
        if (s.bus != r.bus || s.mid != r.mid || s.end != r.end || s.refs[0] != r.refs[0] || s.refs[1] != r.refs[1] ||
            s.refs[2] != r.refs[2])
            return MS_SPLIT;
    }
    // In-car radio/music holds refs=(0,2,1) (player stereo mix + vehicle emitter);
    // on-foot headphones hold refs=(0,2,0) (player stereo mix only, no vehicle emitter).
    // Nearby 3D NPC-car/shop emitters add (+0,+1,+1) each -> (0,1,1), (0,2,2), etc.,
    // distant/paused emitters hold (0,0,1..N), and silent background stations hold (0,0,0).
    // Requiring refs[1] >= 2 && refs[1] > refs[2] admits only player-listened audio.
    if (r.refs[1] >= 2u && r.refs[1] > r.refs[2])
        return MS_CONNECTED;
    if (!r.refs[0] && !r.refs[1] && !r.refs[2])
        return MS_NO_DOWNSTREAM_REFS;
    return MS_PARTIAL;
}

static bool is_audible_police(const WaveObs &o)
{
    // Strictly admit only DualSense / police radio transmissions routed through the single-send
    // terminal radio-DSP submixes (SpchDsp_0..7, buses 119..126, mid < 0, end < 0, refs[0] >= 1):
    //  - Loud DualSense dispatches (peak >= 1.0f, measured 3.07..3.86): admit immediately.
    //  - Quieter DualSense officer radio replies (peak ~0.5, e.g. 0.511): admit when o.pad_audio
    //    confirms live PCM signal on BOTH this SpchDsp bus AND the DualSense hardware output
    //    (bus 128 "Pad", JOAAT 0x4A0CAD48 / M+0x3CD48).
    //  - Silent virtual scanner waves (linked_voices == 0), silent background scanner loops
    //    (pad_audio == false, peak 0.42..0.53), and 3D street speech on bus 5->1 ("Speech", never
    //    sent to the DualSense speaker) are rejected.
    if (!o.linked_voices)
        return false;
    for (uint32_t i = 0; i < o.nvoices; i++)
    {
        const VoiceObs &v = o.voice[i];
        if (!v.linked || v.count != 1u || v.nsends != 1u)
            continue;
        const SendObs &s = v.send[0];
        if (s.mid < 0 && s.end < 0 && s.refs[0] >= 1u &&
            s.peak_bits > 0u && s.peak_bits < 0x7F800000u &&
            (s.peak_bits >= 0x3F800000u || o.pad_audio))
            return true;
    }
    return false;
}

void RageTracker::init(SubsDbReader *db, const TrackerConfig &cfg)
{
    db_ = db, cfg_ = cfg;
    subs_state_init(&st_);
    st_.db_generation = db ? db->generation() : 0u;
    slab_.clear();
    memset(cats_, 0, sizeof(cats_));
    memset(has_meta_, 0, sizeof(has_meta_));
    song_ = {G6SB_NONE, 0};
    media_seen_ms_ = 0;
}

static void cue_text(SubCueText &t, uint32_t idx, const G6sbCue *c)
{
    if (!c)
    {
        memset(&t, 0, sizeof(t));
        t.cue_idx = G6SB_NONE;
        return;
    }
    t.cue_idx = idx, t.zh_off = c->zh_off, t.src_off = c->src_off, t.start_ms = c->start_ms, t.end_ms = c->end_ms;
    t.role_flags = c->role_flags, t.reserved = 0;
}

void RageTracker::set_media(uint32_t track_idx, uint32_t pos_ms, uint32_t now_ms)
{
    SubMediaSlot &m = st_.media;
    const G6sbTrack *t = db_ ? db_->media_track(track_idx) : nullptr;
    if (!t)
        return;
    if (m.track_idx != track_idx)
    {
        // a song interrupted by its station's DJ keeps its identity: back to the same song, the title pill is not shown
        // again
        if (m.track_idx != G6SB_NONE && m.channel == SUBS_CH_MUSIC)
            song_ = {m.track_idx, m.track_since_ms};
        const uint32_t since = track_idx == song_.track ? song_.since_ms : now_ms;
        memset(&m, 0, sizeof(m));
        m.track_idx = track_idx;
        m.track_since_ms = since;
        m.cur.cue_idx = G6SB_NONE, m.prev.cue_idx = G6SB_NONE;
    }
    m.channel = t->channel, m.track_flags = t->flags;
    m.title_off = t->title_off, m.meta_off = t->meta_off, m.duration_ms = t->duration_ms;
    m.pos_ms = pos_ms, m.last_seen_ms = now_ms;
    uint32_t count = 0;
    const G6sbCue *cues = db_->media_cues(track_idx, count);
    const uint32_t k = cues ? g6sb_cue_at(cues, count, pos_ms) : G6SB_NONE;
    const uint32_t abs = k == G6SB_NONE ? G6SB_NONE : t->cue_start + k;
    const uint32_t cur = (m.flags & SUBS_MEDIA_F_CUE) ? m.cur.cue_idx : G6SB_NONE;
    if (abs != cur)
    {
        if (cur != G6SB_NONE)
        {
            m.prev = m.cur;
            m.prev_until_ms = now_ms;
            m.flags |= SUBS_MEDIA_F_PREV;
        }
        if (abs != G6SB_NONE)
        {
            cue_text(m.cur, abs, &cues[k]);
            m.cue_since_ms = now_ms;
            m.flags |= SUBS_MEDIA_F_CUE;
        }
        else
        {
            cue_text(m.cur, 0, nullptr);
            m.flags &= (uint8_t)~SUBS_MEDIA_F_CUE;
        }
    }
    m.flags |= SUBS_MEDIA_F_ACTIVE;
    m.flags &= (uint8_t)~SUBS_MEDIA_F_AMBIGUOUS;
}

bool RageTracker::police_line(uint32_t track_idx, uint32_t pos_ms, SubPoliceLine &ln, uint8_t &category,
                              bool &has_meta)
{
    G6sbTrack t;
    if (!db_ || !db_->track(track_idx, t) || t.channel != SUBS_CH_POLICE)
        return false;
    memset(&ln, 0, sizeof(ln));
    ln.track_idx = track_idx;
    ln.cue_idx = G6SB_NONE;
    ln.role_flags = SUBS_ROLE_DISPATCH;
    // the cue playing at pos_ms; between cues the latest one started (or the first): a line shows its fragment's text
    // for as long as it is held
    G6sbCue c;
    uint32_t ci = db_->cue_at(t, pos_ms, &c);
    if (ci == G6SB_NONE && t.cue_count)
    {
        uint32_t lo = 0, hi = t.cue_count;
        while (lo < hi)
        {
            const uint32_t mid = lo + (hi - lo) / 2u;
            G6sbCue x;
            if (!db_->cue(t.cue_start + mid, x))
                break;
            if (x.start_ms <= pos_ms)
                lo = mid + 1u;
            else
                hi = mid;
        }
        const uint32_t k = lo ? lo - 1u : 0u;
        if (db_->cue(t.cue_start + k, c))
            ci = t.cue_start + k;
    }
    if (ci != G6SB_NONE)
        ln.cue_idx = ci, ln.zh_off = c.zh_off, ln.src_off = c.src_off, ln.role_flags = c.role_flags;
    has_meta = false, category = SUBS_PCAT_GENERAL;
    G6sbPoliceMeta pm;
    if (t.police_idx != G6SB_NONE && db_->police_meta(t.police_idx, pm))
    {
        ln.code_off = pm.code_off, ln.unit_off = pm.unit_off, ln.location_off = pm.location_off;
        ln.vehicle_off = pm.vehicle_off, ln.color_off = pm.color_off;
        ln.priority = pm.priority;
        category = pm.category;
        has_meta = true;
    }
    return true;
}

void RageTracker::rebuild_slab()
{
    slab_.clear();
    if (!db_)
        return;
    char buf[1024];
    const auto put = [&](uint32_t off) {
        if (!off || db_->media_string(off) || slab_.find(off))
            return;
        const int32_t n = db_->read_string(off, buf, sizeof(buf));
        if (n >= 0)
            (void)slab_.add(off, buf, (uint32_t)n);
    };
    const SubPoliceSlot &p = st_.police;
    put(p.label_off);
    for (uint32_t i = 0; i < p.count && i < SUBS_POLICE_LINES_MAX; i++)
    {
        const SubPoliceLine &l = p.lines[i];
        put(l.zh_off), put(l.src_off), put(l.code_off), put(l.unit_off), put(l.location_off), put(l.vehicle_off),
            put(l.color_off);
    }
}

bool RageTracker::observe(WaveObs *obs, uint32_t n, uint32_t now_ms, RageReader *reader, PassResult *res)
{
    PassResult r;
    const SubFrameState before = st_;
    struct Conn
    {
        uint32_t slot, track, pos;
        uint8_t channel;
        bool cue;
        int16_t bus, mid, end;
    };
    Conn conn[64];
    uint32_t nconn = 0;
    struct Pol
    {
        uint32_t track, pos;
        bool ambiguous;
    };
    Pol pol[16];
    uint32_t npol = 0;
    for (uint32_t i = 0; db_ && i < n; i++)
    {
        WaveObs &o = obs[i];
        if (!o.timed)
            continue;
        uint32_t mt[2], pt[2];
        int vm = G6SB_MATCH_NONE, vp = G6SB_MATCH_NONE;
        // 99.9% of upstream Radio keys store 0.01 s (10 ms) quantized duration_estimate values,
        // whose rounding error against PS5 sample counts reaches +/-5 ms (e.g. 695820 vs 695815 ms).
        // Use a 15 ms floor for media closest-match while keeping police at strict header tolerance.
        const uint32_t km = db_->match_media(o.mode, o.stream_id, o.stream_index, o.duration_ms, mt, nullptr, 2, &vm, 15u);
        const uint32_t kp = db_->match_police(o.mode, o.stream_id, o.stream_index, o.duration_ms, pt, nullptr, 2, &vp);
        const uint32_t hits = km + kp;
        if (!hits)
            continue;
        if (kp)
        {
            r.police_timed++;
            if (cfg_.police && npol < 16u)
            {
                if (reader)
                    reader->trace(o);
                if (is_audible_police(o))
                {
                    // the same police track twice in one pass is one line
                    bool dup = false;
                    for (uint32_t j = 0; j < npol && !dup; j++)
                        dup = pol[j].track == pt[0];
                    if (!dup)
                        pol[npol++] = {pt[0], o.pos_ms, vp != G6SB_MATCH_UNIQUE || km != 0u};
                }
            }
        }
        if (km != 1u || kp != 0u) // media needs exactly one track over every channel
            continue;
        const G6sbTrack *t = db_->media_track(mt[0]);
        if (!t || (t->channel == SUBS_CH_RADIO && !cfg_.radio) || (t->channel == SUBS_CH_MUSIC && !cfg_.music))
            continue;
        const uint16_t player_group = reader ? reader->player_radio_group() : RageReader::kGroupUnchecked;
        if (player_group == RageReader::kGroupOff)
            continue;
        if (reader)
            reader->trace(o);
        if (player_group != RageReader::kGroupUnchecked && o.group != player_group)
            continue;
        if (classify_media(o) != MS_CONNECTED || nconn >= 64u)
            continue;
        uint32_t count = 0;
        const G6sbCue *cues = db_->media_cues(mt[0], count);
        // the first linked voice's send carries the path (classify_media checked that every linked voice agrees)
        const SendObs *sp = nullptr;
        for (uint32_t v = 0; v < o.nvoices && !sp; v++)
            if (o.voice[v].linked)
                sp = &o.voice[v].send[0];
        if (!sp)
            continue;
        conn[nconn++] = {o.slot, mt[0], o.pos_ms, t->channel, cues && g6sb_cue_at(cues, count, o.pos_ms) != G6SB_NONE,
                         sp->bus, sp->mid, sp->end};
    }
    r.connected = nconn;

    // ---- media selection (check_audible.py select_media) ----
    if (nconn)
    {
        bool one_path = true;
        for (uint32_t i = 1; i < nconn; i++)
            one_path &= conn[i].bus == conn[0].bus && conn[i].mid == conn[0].mid && conn[i].end == conn[0].end;
        if (!one_path)
            r.choice = MC_MULTIPLE_PATHS;
        else
        {
            const auto rank = [](const Conn &c) { return (c.cue ? 2 : 0) + (c.channel == SUBS_CH_RADIO ? 1 : 0); };
            int best = -1;
            uint32_t win = 0, nwin = 0;
            for (uint32_t i = 0; i < nconn; i++)
            {
                const int k = rank(conn[i]);
                if (k > best)
                    best = k, win = i, nwin = 1;
                else if (k == best)
                    nwin++;
            }
            if (nwin == 1u)
            {
                r.choice = MC_SELECTED;
                r.channel = conn[win].channel, r.track = conn[win].track, r.slot = conn[win].slot;
                r.pos_ms = conn[win].pos;
            }
            else
                r.choice = MC_TIE;
        }
    }
    if (r.choice == MC_SELECTED)
    {
        set_media(r.track, r.pos_ms, now_ms);
        media_seen_ms_ = now_ms;
    }
    else if (st_.media.track_idx != G6SB_NONE)
    {
        st_.media.flags &= (uint8_t)~SUBS_MEDIA_F_ACTIVE;
        if ((int32_t)(now_ms - media_seen_ms_) > (int32_t)cfg_.media_hold_ms)
        {
            memset(&st_.media, 0, sizeof(st_.media));
            st_.media.track_idx = G6SB_NONE, st_.media.cur.cue_idx = G6SB_NONE, st_.media.prev.cue_idx = G6SB_NONE;
        }
    }

    // ---- police stack: newest first, held lines fade in the renderer, expired lines leave ----
    SubPoliceSlot &ps = st_.police;
    for (uint32_t i = 0; i < ps.count; i++)
        ps.lines[i].flags &= (uint8_t)~SUBS_POLICE_F_ACTIVE;
    for (uint32_t j = 0; j < npol; j++)
    {
        uint32_t at = ps.count;
        for (uint32_t i = 0; i < ps.count; i++)
            if (ps.lines[i].track_idx == pol[j].track)
                at = i;
        if (at < ps.count)
        {
            SubPoliceLine &l = ps.lines[at];
            l.last_seen_ms = now_ms;
            l.flags |= SUBS_POLICE_F_ACTIVE;
            l.flags = (uint8_t)((l.flags & ~SUBS_POLICE_F_AMBIGUOUS) | (pol[j].ambiguous ? SUBS_POLICE_F_AMBIGUOUS : 0));
            continue;
        }
        SubPoliceLine ln;
        uint8_t cat = 0;
        bool meta = false;
        if (!police_line(pol[j].track, pol[j].pos, ln, cat, meta))
            continue;
        ln.since_ms = now_ms, ln.last_seen_ms = now_ms;
        ln.flags = (uint8_t)(SUBS_POLICE_F_ACTIVE | (pol[j].ambiguous ? SUBS_POLICE_F_AMBIGUOUS : 0));
        const uint32_t cap = cfg_.police_cap < SUBS_POLICE_LINES_MAX ? cfg_.police_cap : SUBS_POLICE_LINES_MAX;
        const uint32_t keep = ps.count < cap ? ps.count : (cap ? cap - 1u : 0u);
        for (uint32_t i = keep; i > 0; i--)
        {
            ps.lines[i] = ps.lines[i - 1u];
            cats_[i] = cats_[i - 1u], has_meta_[i] = has_meta_[i - 1u];
        }
        if (cap)
        {
            ps.lines[0] = ln, cats_[0] = cat, has_meta_[0] = meta;
            ps.count = (uint8_t)(keep + 1u);
        }
    }
    {
        const uint32_t life = cfg_.police_hold_ms + cfg_.fade_ms + 1000u;
        uint32_t w = 0;
        for (uint32_t i = 0; i < ps.count; i++)
        {
            const SubPoliceLine &l = ps.lines[i];
            if (!(l.flags & SUBS_POLICE_F_ACTIVE) && (int32_t)(now_ms - l.last_seen_ms) > (int32_t)life)
                continue;
            ps.lines[w] = l, cats_[w] = cats_[i], has_meta_[w] = has_meta_[i];
            w++;
        }
        for (uint32_t i = w; i < SUBS_POLICE_LINES_MAX; i++)
            memset(&ps.lines[i], 0, sizeof(ps.lines[i]));
        ps.count = (uint8_t)w;
        uint8_t prio = 0, cat = SUBS_PCAT_GENERAL;
        bool cat_set = false;
        for (uint32_t i = 0; i < w; i++)
        {
            if (ps.lines[i].priority > prio)
                prio = ps.lines[i].priority;
            if (!cat_set && has_meta_[i])
                cat = cats_[i], cat_set = true;
        }
        ps.priority = prio, ps.category = cat;
    }
    r.police_lines = npol;

    st_.now_ms = now_ms;
    st_.db_generation = db_ ? db_->generation() : 0u;
    // the slab follows the lines' strings
    bool lines_changed = before.police.count != ps.count;
    for (uint32_t i = 0; !lines_changed && i < ps.count; i++)
        lines_changed = before.police.lines[i].track_idx != ps.lines[i].track_idx ||
                        before.police.lines[i].cue_idx != ps.lines[i].cue_idx;
    if (lines_changed || before.police.label_off != ps.label_off)
        rebuild_slab();
    if (res)
        *res = r;
    SubFrameState a = before, b = st_;
    a.now_ms = b.now_ms = 0, a.seq = b.seq = 0;
    return memcmp(&a, &b, sizeof(a)) != 0;
}

// ---------------------------------------------------------------------------------------------------------------------
// SubsChannel

SubsChannel::SubsChannel() : seq_(0)
{
    subs_state_init(&snap_.st);
    snap_.slab.clear();
}

void SubsChannel::publish(const SubFrameState &st, const TextSlab &slab)
{
    const uint32_t s = seq_.load(std::memory_order_relaxed);
    seq_.store(s + 1u, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    memcpy(&snap_.st, &st, sizeof(st));
    snap_.st.seq = s + 2u;
    memcpy(&snap_.slab, &slab, sizeof(slab));
    std::atomic_thread_fence(std::memory_order_release);
    seq_.store(s + 2u, std::memory_order_release);
}

bool SubsChannel::read(SubsSnapshot &out, uint32_t max_tries) const
{
    for (uint32_t i = 0; i < max_tries; i++)
    {
        const uint32_t a = seq_.load(std::memory_order_acquire);
        if (a & 1u)
            continue;
        memcpy(&out, &snap_, sizeof(out));
        std::atomic_thread_fence(std::memory_order_acquire);
        if (seq_.load(std::memory_order_relaxed) == a)
            return true;
    }
    return false;
}

} // namespace subs

// scene.h - sample SubFrameState + string pool for the host tests and the preview. All text is original sample text.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <cstring>
#include <string>

#include "../../src/common/subs_format.h"

struct StringPool
{
    std::string data = std::string(1, '\0'); // offset 0: the empty string
    uint32_t add(const char *s)
    {
        if (!s || !*s)
            return 0;
        const uint32_t off = (uint32_t)data.size();
        data += s;
        data.push_back('\0');
        return off;
    }
    const char *ptr() const
    {
        return data.data();
    }
    uint32_t size() const
    {
        return (uint32_t)data.size();
    }
};

enum class SceneKind
{
    MusicAndPolice, // the main preview: a song with bilingual lyrics + a three-line pursuit dispatch
    RadioTalk,      // a radio talk segment, no police
};

struct Scene
{
    StringPool pool;
    SubFrameState st;
};

inline void scene_cue(SubCueText &c, StringPool &p, uint32_t idx, const char *zh, const char *src, uint32_t start,
                      uint32_t end, uint16_t role)
{
    c.cue_idx = idx, c.zh_off = p.add(zh), c.src_off = p.add(src), c.start_ms = start, c.end_ms = end;
    c.role_flags = role;
}

// t: the clock value the scene is built around (the renderer evaluates at t as well, unless told otherwise)
inline Scene make_scene(SceneKind kind, uint32_t t)
{
    Scene sc;
    StringPool &p = sc.pool;
    SubFrameState &st = sc.st;
    subs_state_init(&st);
    st.now_ms = t;
    st.db_generation = 0x5EED0001u;
    SubMediaSlot &m = st.media;
    if (kind == SceneKind::MusicAndPolice)
    {
        m.channel = SUBS_CH_MUSIC;
        m.flags = SUBS_MEDIA_F_ACTIVE | SUBS_MEDIA_F_CUE | SUBS_MEDIA_F_PREV;
        m.track_flags = G6SB_TRACK_F_LYRICS;
        m.track_idx = 7;
        m.title_off = p.add("Neon Tides");
        m.meta_off = p.add("The Sunset Arcade");
        m.duration_ms = 214000, m.pos_ms = 48200;
        m.track_since_ms = t - 2600, m.last_seen_ms = t, m.cue_since_ms = t - 1400, m.prev_until_ms = t - 1400;
        scene_cue(m.cur, p, 41, "霓虹映着海风，我们沿着海岸一路向南", "Neon in the sea breeze, we ride the coast road south",
                  46800, 51200, SUBS_ROLE_SINGER);
        scene_cue(m.prev, p, 40, "午夜的收音机还在唱着旧日的歌", "The midnight radio still plays the songs of yesterday",
                  42100, 46800, SUBS_ROLE_SINGER);

        SubPoliceSlot &pol = st.police;
        pol.count = 3;
        pol.priority = SUBS_PRIO_URGENT;
        pol.category = SUBS_PCAT_PURSUIT;
        SubPoliceLine &a = pol.lines[0];
        a.track_idx = 901, a.cue_idx = 1201;
        a.zh_off = p.add("所有单位注意，嫌疑车辆正沿海滨大道向北高速逃逸");
        a.src_off = p.add("All units, suspect vehicle fleeing north on Ocean Drive at high speed");
        a.code_off = p.add("10-80"), a.unit_off = p.add("2-ADAM-14");
        a.location_off = p.add("海滨大道北段"), a.color_off = p.add("黑色"), a.vehicle_off = p.add("双门跑车");
        a.since_ms = t - 900, a.last_seen_ms = t, a.role_flags = SUBS_ROLE_DISPATCH, a.priority = SUBS_PRIO_URGENT;
        a.flags = SUBS_POLICE_F_ACTIVE;
        SubPoliceLine &b = pol.lines[1];
        b.track_idx = 902, b.cue_idx = 1202;
        b.zh_off = p.add("收到，二组正在接近，预计一分钟内抵达");
        b.src_off = p.add("Copy, unit two closing in, ETA under one minute");
        b.since_ms = t - 4300, b.last_seen_ms = t - 2600, b.role_flags = SUBS_ROLE_OFFICER;
        b.priority = SUBS_PRIO_ELEVATED;
        SubPoliceLine &c = pol.lines[2];
        c.track_idx = 903, c.cue_idx = 1203;
        c.zh_off = p.add("空中支援已就位，目标仍在视线范围内");
        c.src_off = p.add("Air support on station, target still in sight");
        c.since_ms = t - 6400, c.last_seen_ms = t - 4100, c.role_flags = SUBS_ROLE_AIR;
        c.priority = SUBS_PRIO_ELEVATED;
    }
    else
    {
        m.channel = SUBS_CH_RADIO;
        m.flags = SUBS_MEDIA_F_ACTIVE | SUBS_MEDIA_F_CUE;
        m.track_flags = G6SB_TRACK_F_TALK;
        m.track_idx = 12;
        m.title_off = p.add("深夜热线");
        m.meta_off = p.add("Coastline 88.4 FM");
        m.duration_ms = 96000, m.pos_ms = 12500;
        m.track_since_ms = t - 1800, m.last_seen_ms = t, m.cue_since_ms = t - 700;
        scene_cue(m.cur, p, 310, "各位夜猫子，欢迎回来。今晚的话题是：你在这座城市里最难忘的一次迷路。",
                  "Night owls, welcome back. Tonight: the time you got most lost in this city.", 11200, 15800,
                  SUBS_ROLE_HOST);
    }
    return sc;
}

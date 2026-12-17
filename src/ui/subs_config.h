// subs_config.h - /data/gtavi-subs/config.ini -> SubsConfig (schema: docs/RENDER_ARCH.md section 7).
//
// INI syntax: [section] headers, key = value lines, ';' or '#' comments, case-insensitive names, surrounding spaces
// ignored. Unknown sections / keys and invalid values are reported and leave the default; numbers outside their range
// are clamped and reported. The parser takes the file's bytes (no file I/O here).
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "../common/subs_format.h"

namespace subs
{

enum class ConfigIssueKind : uint8_t
{
    UnknownSection,
    UnknownKey,
    BadValue,
    Clamped,
    Syntax,
    PathTooLong,
};

struct ConfigIssue
{
    uint32_t line;
    ConfigIssueKind kind;
};

// starts from subs_config_defaults(); returns the number of issues (all of them, even past max_issues)
int parse_config(const char *text, size_t len, SubsConfig &cfg, ConfigIssue *issues, int max_issues);

// the default configuration as INI text (what an installer writes); returns the bytes written (excluding the NUL)
size_t format_default_config(char *buf, size_t cap);

} // namespace subs

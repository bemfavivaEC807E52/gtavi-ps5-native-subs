# Third-party code in `src/ui/third_party`

| File | Upstream | Version | License | SHA-256 |
|---|---|---|---|---|
| `stb_truetype.h` | Sean Barrett, `nothings/stb` (copy taken from Dear ImGui's `imstb_truetype.h`, which carries three upstream bug fixes marked `[DEAR IMGUI]`: an FDSelect bounds fix, a division-by-zero guard and an unused-variable fix) | 1.26 | MIT or Public Domain (choice), see the end of the file | `941a95c9f36771aab45062e977596785aa9cfaa508a523f6c34ace84b5916780` |

The file is byte-identical to the source copy (CRLF line endings kept). It is compiled once, in
`src/ui/subs_font_stb.cpp`, with `STBTT_STATIC` and with every libc / libm hook (`STBTT_malloc`, `STBTT_free`,
`STBTT_sqrt`, `STBTT_pow`, `STBTT_ifloor`, ...) bound to `src/ui/subs_math.h` and a per-glyph scratch arena, so the
module needs neither `malloc` nor libm.

stb_truetype performs no range checking on font data. The font is a trusted local file installed by the user
(`/data/gtavi-subs/font.ttf`); `subs_font_stb.cpp` checks the table directory against the file size before use.

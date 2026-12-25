# LocalizeText: the game's text objects, inline '^' codes, and the line 995 assert

How BBCF (Steam build 11073075) turns a text object into glyphs, mapped 2026-12-23 for the
"BB_Assert line 995" crash on player names (reported by gio, @giodotblue, 12-23: names such as
"年", "ぞぞ", "❤^" crash the game). Static analysis of the archive decompile and the assembly of
every function below; the fix is `src/Game/CaretTextGuard.cpp`.

## Summary

Everything the UI writes goes through a text object (constructed by `FUN_00407EA0`, about
0x380 bytes, usually on the caller's stack). The fields that matter here:

| Offset | Meaning |
|---|---|
| +0x004 | laid out already (the layout pass returns at once when set) |
| +0x008 | line count (layout output) |
| +0x00C | widest line in pixels (layout output) |
| +0x010 | per-line widths, int[] (layout output) |
| +0x1A4 | the UTF-16 buffer the token reader walks (layout output) |
| +0x1A8 | per-line character counts, short[] (layout output) |
| +0x314 | the source string |
| +0x330 | raw text: 1 = the string is shown as is, not looked up as a localization id |
| +0x364 | wide: 1 = +0x314 is already UTF-16, and inline codes are OFF |
| +0x370 | wrap width (0 = no wrapping) |

`LocalizeText_Layout` (0x006AF180) gets the UTF-16 buffer from `LocalizeText_GetWideText`
(0x006B2CC0), then walks it with `LocalizeText_NextToken` (0x006B1CE0) to count lines and
measure widths. The two draw passes (`LocalizeText_Draw` 0x006B13B0 and `LocalizeText_DrawAlt`
0x006AF7D0) call the layout first and then walk the same buffer with the same token reader, so
measuring and drawing always agree.

**Inline codes.** With +0x364 == 0 the token reader treats `^` as the start of a code:
`^<letter><text>;`. Letters: `n` new line (kind 2), `m` a named glyph (kind 3, the text goes to
`Glyph_Resolve` 0x00695B00: button pictures), `d` (kind 4), `s<digit>` (kind 5), anything else
a character token with the letter. The text between the letter and `;` is copied into a 32-byte
local. If the string ends (a 0) or 32 characters pass before the `;`, the reader calls
`FUN_004D1B60("..\\..\\BBSrc\\Scene\\Consumer\\cons_LocalizeText.cpp", 0x3E3 = 995, ...)`, which
logs to logs/assert.txt, shuts Steam down, shows "BB_Assert ... line - 995" and posts WM_QUIT.
The reader's loop does not advance after the assert, so it is fatal in practice.

## Why player names hit it

`LocalizeText_GetWideText` with +0x364 == 0 widens the narrow string at +0x314 one byte per
UTF-16 unit (0x006B2EB2..0x006B2ED6, into the static buffer 0x016B3CA8). When the string there is
really a UTF-16 name, every byte becomes a character of its own:

- "年" U+5E74 = bytes 74 5E 00 00 -> `t`, `^`, end: a code with no letter and no `;`.
- "ぞぞ" U+305E = 5E 30 5E 30 -> `^0^0`. The game's only guard (0x006B2EE0: when +0x330 is set,
  a FIRST character `^` becomes `A`) turns it into `A0^0`, and the second `^` asserts. That is
  why gio saw it "after the first byte".
- "❤^" = 64 27 5E 00 -> `d'^` then the end.
- An ASCII character before the 0x5E byte puts a 00 byte first ("a^" = 61 00 5E 00), and the
  narrow walk stops at it: no crash, which is why mixed names are mostly safe.

The four name objects of the ranked match-found and searching panels (`Automatch_DrawSearching`
0x004A2CA0, `Automatch_DrawMatchFound` 0x004A3440, `Automatch_DrawPlayerCard` 0x004A3A90,
`FUN_004A61A0`) set +0x364 = 1 next to the `Battle_Get` call that sets +0x330, so they are wide,
with codes off, and safe. The screen gio's screenshot shows (a player room's "Match is ready"
panel) uses another raw object with +0x364 == 0; which of the about fifty raw text objects
without +0x364 it is (0x004D4A80, 0x004D56A0, 0x004D6AE0, 0x004D79F0, 0x004D8A60 are the room
UI candidates) is not pinned: the fix does not depend on it.

## The fix (CaretTextGuard)

A 6-byte entry hook on `LocalizeText_NextToken` (its prologue `55 8B EC 83 EC 2C`; the four
callers 0x006AF263, 0x006AF35D, 0x006AFCD7, 0x006B18C6 call the entry, nothing branches into
bytes 1..5). With codes on and a `^` under the cursor, it runs the game's own end test ahead of
the game: letter present, then a `;` within 32 characters. When the code is closed (every string
the game ships, and any name that happens to contain a closed code) the original function runs
unchanged. When it is not, the hook answers what the reader returns with codes off: the `^` as a
plain character (kind 0, character 0x5E in the high word), cursor + 1. Layout and drawing both go
through the reader, so the `^` is measured and drawn the same. Display only; no gameplay state,
no network traffic.

Dev test: automation command 14 (`bbcfctl seq textwidth:-1`) lays sample byte strings out
through `LocalizeText_Layout` on a raw narrow text object and logs lines and widths.

## Functions

| VA | Name | Size | Level | Notes |
|---|---|---|---|---|
| 0x006B1CE0 | LocalizeText_NextToken | 333 | L2 | cdecl(cursor, formatting), plain ret. cursor = const uint16_t** (advanced past the token), formatting = bool (+0x364 == 0 at every caller). Returns kind in the low word (0 char, 1 end, 2 new line, 3 glyph + id, 4 `^d`, 5 `^s` + digit) and the character or value in the high word. Asserts line 995 on an unclosed `^` code (end or 32 characters before `;`). Hooked by CaretTextGuard. |
| 0x006AF180 | LocalizeText_Layout | 1039 | L1 | fastcall(holder), plain ret; holder[0] = the text object, holder[1] cleared. Returns at once if +0x4 is set; else +0x1A4 = LocalizeText_GetWideText, then lines/widths into +0x8, +0xC, +0x10, +0x1A8; wraps at +0x370 when > 0. Sets the global current object 0x0161E404 (printed by the assert). |
| 0x006AF5C0 | LocalizeText_Measure | 87 | L1 | cdecl(text object): calls LocalizeText_Layout. 20 callers (ranked panels, prompts). |
| 0x006B2CC0 | LocalizeText_GetWideText | 625 | L1 | fastcall(holder) -> UTF-16 text. +0x364 != 0: returns +0x314 as is. Else, unless +0x330 is set, tries +0x314 as a localization id (platform-suffixed variants via Localize_Helper); otherwise widens +0x314 byte by byte into 0x016B3CA8 and, when +0x330 is set, turns a leading `^` into `A`. |
| 0x006B13B0 | LocalizeText_Draw | 2231 | L1 | thiscall(holder, cutAt, maxWidth, offset): layout, then one NextToken walk per line; `cutAt` replaces the rest with an ellipsis. Caller 0x006B01E0. |
| 0x006AF7D0 | LocalizeText_DrawAlt | 2191 | L1 | Second draw pass with the same layout + NextToken walk; callers 0x006B0060, 0x006B0170. |
| 0x004D1B60 | BB_Assert | 51 | L2 | cdecl(file, line, fmt, ...): vsprintf into 0x00EC1C60, then FUN_0044EEA0 (assert.txt, SteamAPI_Shutdown, MessageBoxA "Error", PostQuitMessage). Fatal. |

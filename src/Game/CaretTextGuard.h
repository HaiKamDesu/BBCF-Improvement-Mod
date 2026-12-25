#pragma once

// Fixes the game's "BB_Assert line 995" crash (cons_LocalizeText.cpp) on text with a stray '^'.
//
// LocalizeText_NextToken (0x006B1CE0) reads one character of a text object's UTF-16 buffer. With
// inline formatting allowed (text object +0x364 == 0), '^' opens a code: "^<letter><up to 32
// characters>;" ("^n;" new line, "^m<glyph>;" a button picture, ...). It asserts when the string
// ends or 32 characters pass before the ';', and the assert quits the game.
//
// Raw text such as a player's name is built by LocalizeText_GetWideText (0x006B2CC0) by
// widening the object's narrow string one byte per character. A name held as UTF-16 therefore
// shows the game every high and low byte as a character of its own, and any character with a
// 0x5E byte (U+5Exx kanji such as 年, U+xx5E such as ぞ, or a real '^') opens a code that never
// closes. The game only patched the very first character ('^' -> 'A' when +0x330 is set).
//
// The guard makes an unterminated code what it would be with formatting off: the '^' itself,
// one character. Text whose codes are closed - every string the game ships - goes to the
// original function unchanged. Drawing and width measuring use the same function, so the two
// stay in step. Display only: nothing here touches gameplay or the network.
void InstallCaretTextGuard();

// Dev test (automation command 14): measures sample strings with the game's own width pass
// (LocalizeText_Layout 0x006AF180) on a raw text object and logs the result. sample -1 = all.
int CaretTextGuard_MeasureSample(int sample);

// PSPURP text size for floating text (speech, messages, textual overlays, hover-label GUIs).
// Per game: <game>/display.cfg (written by the HOME menu / the desktop app; same format for every engine):
//   [display]
//   text_scale=auto | off | 1 | 1.25 | 1.5 | 2     (default auto)
// psp.cfg [graphics] text_scale is read when display.cfg has none.
// Auto: text whose font would be shorter than PSP_TEXT_MIN_PX screen pixels is enlarged just enough (max 2x);
// games whose text is already readable stay untouched. The game's own GUI layouts are never scaled.
#pragma once

namespace psp_text
{
// (re)reads display.cfg / psp.cfg; logs the mode
void load();
// factor (>= 1) for text drawn with this font at the current screen scale; 1 = draw normally
float factor(int font);
}

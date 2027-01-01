// Fonts by name and laid out text, shared by UIKit's labels, the measuring selectors and SceneKit's text.
#pragma once
#include <string>
#include <vector>

#include "app.hpp"
#include "gfx/ttf.hpp"

namespace app {

struct FontExt : Ext { std::string name = "Helvetica"; double size = 12; bool bold = false; int level = 0; };   // level: 1 superior figures, -1 inferior, 2 small root index

struct Face { const ttf::Font* font = nullptr; bool own = false; };   // own: the app brought it, so only we can draw it
Face face_named(const std::string& name);
Face face_of(id font);
bool fonts_register(const std::string& path);             // a font file; its names become available
struct FontMetrics { double ascent, descent, cap, x; };
FontMetrics font_metrics(id font);

struct TextLine { std::u16string text; double width = 0; };
double text_width(const std::u16string& s, id font, double size);
// Lines broken at words; at most `most` of them (0: any number), the last one ending in an ellipsis when text is left.
std::vector<TextLine> text_lines(const std::u16string& s, id font, double size, double width, long most);

struct GlyphBitmap { int w = 0, h = 0, x = 0, y = 0; std::vector<uint8_t> cover; };
const GlyphBitmap* glyph_bitmap(const ttf::Font* font, uint32_t code, double size);   // cached; null when it has no ink
const ttf::Font* face_for(Face face, uint32_t code);      // the face itself, or the system's when it lacks the glyph

}  // namespace app

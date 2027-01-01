// Attributed strings and their layout, shared by TextKit (app_text.cpp), UILabel and UITextView.
#pragma once
#include <string>
#include <vector>

#include "app_font.hpp"

namespace app {

// The text of an NSParagraphStyle.
struct ParagraphExt : Ext {
    long align = 4, line_break = 0;   // NSTextAlignmentNatural, NSLineBreakByWordWrapping
    double line_spacing = 0, before = 0, after = 0, head = 0, first_head = 0, tail = 0, min_line = 0, max_line = 0, multiple = 0;
};

struct TextPiece {                    // characters of one line that share their attributes
    NSUInteger start = 0;
    std::u16string text;
    id font = nullptr;                // kept by the attributed string
    double size = 0, kern = 0, x = 0, baseline = 0, width = 0;
    double color[4] = {0, 0, 0, 1};
    id image = nullptr;               // an attachment, drawn in `box` instead of the text
    CGRect box{};                     // from (x, baseline), y down
};
struct TextFragment {                 // one line
    NSUInteger start = 0, length = 0; // with the line break that ends it
    CGRect rect{}, used{};
    double baseline = 0;              // from the top of the frame
    std::vector<double> x;            // where each character starts, then where the last one ends
    std::vector<double> raise;        // each character's NSBaselineOffset
};
struct TextFrame {
    std::vector<TextFragment> lines;
    std::vector<TextPiece> pieces;
    CGRect used{}, extra{};           // extra: the empty line after a final line break
    double width = 0;
};
struct TextStyle {                    // for characters that have no attributes of their own
    id font = nullptr;
    double color[4] = {0, 0, 0, 1};
    long align = 4;
};

// Lays out an NSAttributedString in lines `width` points wide (0 or less: no limit), at most `most` of them (0: all).
TextFrame text_frame(id string, double width, double padding, long most, const TextStyle& style = {});
void text_frame_draw(id context, const TextFrame& frame, CGPoint at, NSRange characters);
id attributed_string(const std::u16string& s, id attributes);          // autoreleased
bool attributed_uniform(id string);                                     // one set of attributes for all of it
CGRect glyph_bounds(id font, uint32_t code);                            // the ink, y up from the baseline
double glyph_advance(id font, uint32_t code, double size);

// A run of characters at a baseline, through the context's transform.
void cg_draw_text(id context, const std::u16string& text, id font, double size, double kern, const double color[4], CGPoint at);

}  // namespace app

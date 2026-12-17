// Private to theme/config/fileview/preview/thumbs/clipboard. Other ui files should use ui.h.
#pragma once
#include "ui.h"
#include <string_view>

namespace tk::ui {

// ---------- background work (thumbs.cpp) ----------
// FLTK's SVG rasteriser keeps a function-static scratch object and its pixmap converter uses
// globals, so every image decode runs on ONE worker thread and never touches FLTK drawing state.
// `dropped` (optional) runs on the UI thread if the job is discarded because the queue is full.
void image_task(Fn run, bool urgent, Fn dropped = {});
void io_task(Fn run);                         // short-lived thread; may block on a slow mount without stalling others

struct Pixels { std::unique_ptr<unsigned char[]> rgb; int w = 0, h = 0, orig_w = 0, orig_h = 0; std::string err; };
// Worker thread only. Bounded by file size and header dimensions before decoding. Never upscales.
// Result is RGB composited over the theme background and fits in max_w x max_h.
std::shared_ptr<Pixels> decode_image(const std::string& path, int64_t mtime, int max_w, int max_h);
Fl_RGB_Image* to_image(Pixels& p);            // UI thread; takes ownership of the pixels
bool image_ext(std::string_view name);        // cheap extension test
std::string_view ext_of(std::string_view name);

// ---------- clipboard.cpp ----------
std::vector<std::string> parse_uris(const std::string& text, bool* cut = nullptr);
void remember_drag(const std::string& text);
void native_uris(bool on);                                    // receive file lists as exact URIs; on only around our own paste or drop
void set_drag_text(const std::vector<std::string>& paths, std::string& out);

// ---------- fileview.cpp ----------
void fileviews_restyle();                     // font or column settings changed
OpDone select_results_in(const std::string& dir);   // selects op results if the user has not touched the selection since

// ---------- drawing helpers (theme.cpp) ----------
enum class Align : uint8_t { Left, Right, Center };
int char_w();                                 // advance of one monospace cell at theme.size
std::string_view clean_name(std::string_view raw, std::string& buf);  // displayable UTF-8, no control characters
int text_w(std::string_view utf8);
// Draws one line clipped to w; long text is shortened with '~' (in the middle when `middle`). Returns drawn width.
int draw_line(std::string_view utf8, int x, int baseline, int w, Align a = Align::Left, bool middle = false, bool* cut = nullptr);
int baseline_in(int y, int h);
Fl_Color type_color(const Entry& e);
}

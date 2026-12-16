// Aseprite MCP server (C++)
// Copyright (C) 2026  Igara Studio S.A.
//
// This program is distributed under the terms of
// the End-User License Agreement for Aseprite.

// Port of tools/text.py + core/fonts.py.
//
// Aseprite's Lua API has no text drawing, so glyphs are rasterised
// outside Aseprite and blitted in. The Python reference used Pillow;
// this port uses the Win32 GDI (AddFontResourceEx + ExtTextOut into a
// 32bpp DIB) to produce the same binary "ink" pixel set: white text on
// black, coverage read back from the red channel and thresholded
// (antialias=false -> >=128, antialias=true -> >=1). Outline, shadow,
// faux-bold dilation, anchor resolution and metrics replicate
// fonts.py::shape() exactly. The stamp is then painted with the
// palette+runs pset() Lua pattern used by tools_draw_extra.cc.
//
// Deviation: bitmap sprite-sheet fonts (font.json + PNG sheets) are
// listed by list_text_fonts but cannot be rasterised here (the MCP
// layer has no PNG decoder); using one returns an error.

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #include <windows.h>
  #include <wingdi.h>
  #include <cwchar>
  // Declared in wingdi.h only for recent SDKs; link against gdi32.
  extern "C" BOOL WINAPI GetFontResourceInfoW(LPCWSTR lpFileName,
                                            DWORD* cFonts,
                                            LOGFONTW* lpLogFont,
                                            DWORD cbBuf);
#endif

#include "aseprite_process.h"
#include "json11.hpp"
#include "lua.h"
#include "src/mcp/tool_args.h"
#include "src/mcp/tool_registry.h"

namespace aseprite_mcp {
namespace {

using Point = std::pair<int, int>;
using PointSet = std::set<Point>;
using Rgba = std::array<int, 4>;
using PixelMap = std::map<Point, Rgba>;

// Anchor names accepted by draw_text (same set as text.py).
const char* const kAnchors[] = {
    "topleft",   "top",        "topright", "left",   "center",
    "right",     "bottomleft", "bottom",   "bottomright",
    "baselineleft", "baseline", "baselineright",
};

// Sorted anchor list for the error message (Python sorted(_ANCHORS)).
const char* const kAnchorsSorted[] = {
    "baseline", "baselineleft", "baselineright", "bottom", "bottomleft",
    "bottomright", "center", "left", "right", "top", "topleft",
    "topright",
};

bool IsAnchor(const std::string& anchor) {
  for (const char* a : kAnchors)
    if (anchor == a)
      return true;
  return false;
}

std::string Lower(std::string s) {
  for (char& c : s) {
    if (c >= 'A' && c <= 'Z')
      c = static_cast<char>(c - 'A' + 'a');
  }
  return s;
}

// ---------------------------------------------------------------------------
// Font discovery (port of fonts.py::_iter_user_fonts/_iter_system_fonts)
// ---------------------------------------------------------------------------

const char* const kFontExts[] = {".ttf", ".otf", ".ttc"};

bool HasFontExtension(const std::string& name) {
  std::string lower = Lower(name);
  for (const char* ext : kFontExts)
    if (lower.size() >= std::strlen(ext) &&
        lower.compare(lower.size() - std::strlen(ext), std::strlen(ext),
                      ext) == 0)
      return true;
  return false;
}

std::filesystem::path UserFontDir() {
  const char* up = std::getenv("USERPROFILE");
  if (up && *up)
    return std::filesystem::path(up) / ".aseprite-mcp" / "fonts";
  const char* home = std::getenv("HOME");
  if (home && *home)
    return std::filesystem::path(home) / ".aseprite-mcp" / "fonts";
  return {};
}

// System font dirs, Windows edition of fonts.py::_SYSTEM_FONT_DIRS.
std::vector<std::filesystem::path> SystemFontDirs() {
  std::vector<std::filesystem::path> dirs;
  const char* windir = std::getenv("WINDIR");
  if (!windir || !*windir)
    windir = std::getenv("SystemRoot");
  if (windir && *windir)
    dirs.emplace_back(std::filesystem::path(windir) / "Fonts");
  dirs.emplace_back("C:\\Windows\\Fonts");
  const char* local = std::getenv("LOCALAPPDATA");
  if (local && *local)
    dirs.emplace_back(std::filesystem::path(local) / "Microsoft" /
                      "Windows" / "Fonts");
  return dirs;
}

struct FontEntry {
  std::string name;  // file stem, or directory name for bitmap fonts
  std::string kind;  // "truetype" | "bitmap"
  std::filesystem::path path;
  std::string source;  // "user" | "system"
};

void ScanFontDir(const std::filesystem::path& dir,
                 const std::string& source,
                 bool allow_bitmap_dirs,
                 std::vector<FontEntry>* out) {
  std::error_code ec;
  if (!std::filesystem::is_directory(dir, ec))
    return;
  std::vector<std::filesystem::path> entries;
  for (const auto& e : std::filesystem::directory_iterator(dir, ec))
    entries.push_back(e.path());
  std::sort(entries.begin(), entries.end());
  for (const auto& p : entries) {
    std::error_code ec2;
    if (allow_bitmap_dirs &&
        std::filesystem::is_directory(p, ec2) &&
        std::filesystem::exists(p / "font.json", ec2)) {
      out->push_back(FontEntry{p.filename().string(), "bitmap", p,
                               source});
    } else if (std::filesystem::is_regular_file(p, ec2) &&
               HasFontExtension(p.filename().string())) {
      out->push_back(FontEntry{p.stem().string(), "truetype", p, source});
    }
  }
}

// Port of fonts.py::available_fonts: user fonts first, then system,
// de-duplicated by lower-case name.
std::vector<FontEntry> AvailableFonts() {
  std::vector<FontEntry> found;
  std::set<std::string> seen;
  auto add_dir = [&](const std::filesystem::path& dir,
                     const std::string& source,
                     bool allow_bitmap_dirs) {
    std::vector<FontEntry> local;
    ScanFontDir(dir, source, allow_bitmap_dirs, &local);
    for (const auto& e : local) {
      std::string key = Lower(e.name);
      if (seen.count(key))
        continue;
      seen.insert(key);
      found.push_back(e);
    }
  };
  std::filesystem::path user = UserFontDir();
  if (!user.empty())
    add_dir(user, "user", true);
  for (const auto& dir : SystemFontDirs())
    add_dir(dir, "system", false);
  return found;
}

// ---------------------------------------------------------------------------
// Font resolution (port of fonts.py::load_font)
// ---------------------------------------------------------------------------

struct ResolvedFont {
  bool is_bitmap = false;
  std::string name;
  std::filesystem::path path;  // truetype file
  std::wstring face;           // GDI family name (truetype)
};

#ifdef _WIN32
std::wstring Utf8ToWide(const std::string& s) {
  if (s.empty())
    return {};
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(),
                              static_cast<int>(s.size()), nullptr, 0);
  if (n <= 0)
    return {};
  std::wstring w(static_cast<size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()),
                      w.data(), n);
  return w;
}

std::string WideToUtf8(const std::wstring& w) {
  if (w.empty())
    return {};
  int n = WideCharToMultiByte(CP_UTF8, 0, w.data(),
                              static_cast<int>(w.size()), nullptr, 0,
                              nullptr, nullptr);
  if (n <= 0)
    return {};
  std::string s(static_cast<size_t>(n), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                      s.data(), n, nullptr, nullptr);
  return s;
}
#endif

// TrueType/OTF path: privately register the file with GDI and read back
// the real family name via GetFontResourceInfo (file stems do not
// always match, e.g. arialbd.ttf -> "Arial").
bool LoadFontFaceFromFile(const std::filesystem::path& path,
                          std::wstring* face) {
#ifdef _WIN32
  std::wstring wpath = Utf8ToWide(path.generic_string());
  int added = AddFontResourceExW(wpath.c_str(), FR_PRIVATE, nullptr);
  if (added <= 0)
    added = AddFontResourceW(wpath.c_str());
  if (added <= 0)
    return false;

  LOGFONTW lf{};
  DWORD num_fonts = 0;
  if (GetFontResourceInfoW(wpath.c_str(), &num_fonts, &lf, sizeof(lf)) &&
      num_fonts > 0 && lf.lfFaceName[0] != L'\0') {
    *face = lf.lfFaceName;
    return true;
  }
  // Fallback: use the file stem as the family name.
  std::wstring stem = Utf8ToWide(path.stem().string());
  if (stem.empty())
    return false;
  *face = stem;
  return true;
#else
  (void)path;
  (void)face;
  return false;
#endif
}

// Fallback resolver: match an installed family name (e.g. "Arial") via
// EnumFontFamilies, for fonts that need no private registration.
#ifdef _WIN32
struct FamilySearch {
  std::wstring wanted;
  bool found = false;
  std::wstring face;
};

int CALLBACK EnumFamilyProc(const LOGFONTW* lf,
                            const TEXTMETRICW*,
                            DWORD,
                            LPARAM lp) {
  auto* s = reinterpret_cast<FamilySearch*>(lp);
  if (_wcsicmp(lf->lfFaceName, s->wanted.c_str()) == 0) {
    s->found = true;
    s->face = lf->lfFaceName;
    return 0;  // stop enumeration
  }
  return 1;
}
#endif

bool FindInstalledFamily(const std::string& spec, std::wstring* face) {
#ifdef _WIN32
  HDC screen = GetDC(nullptr);
  if (!screen)
    return false;
  FamilySearch search;
  search.wanted = Utf8ToWide(spec);
  EnumFontFamiliesExW(screen, nullptr, EnumFamilyProc,
                      reinterpret_cast<LPARAM>(&search), 0);
  ReleaseDC(nullptr, screen);
  if (search.found) {
    *face = search.face;
    return true;
  }
#endif
  (void)spec;
  (void)face;
  return false;
}

std::map<std::string, ResolvedFont> g_font_cache;

bool LooksLikePath(const std::string& spec) {
  return spec.find('/') != std::string::npos ||
         spec.find('\\') != std::string::npos ||
         spec.find(':') != std::string::npos || HasFontExtension(spec);
}

// Port of fonts.py::load_font. Returns false and fills *err on failure.
bool LoadFont(const std::string& spec, ResolvedFont* out, std::string* err) {
  auto cached = g_font_cache.find(spec);
  if (cached != g_font_cache.end()) {
    *out = cached->second;
    return true;
  }

  ResolvedFont resolved;
  bool found = false;

  if (LooksLikePath(spec)) {
    std::filesystem::path p(spec);
    std::error_code ec;
    if (std::filesystem::is_directory(p, ec) &&
        std::filesystem::exists(p / "font.json", ec)) {
      resolved.is_bitmap = true;
      resolved.name = p.filename().string();
      resolved.path = p;
      found = true;
    } else if (std::filesystem::is_regular_file(p, ec)) {
      std::wstring face;
      if (!LoadFontFaceFromFile(p, &face)) {
        *err = "Could not load font " + p.generic_string();
        return false;
      }
      resolved.is_bitmap = false;
      resolved.name = p.stem().string();
      resolved.path = p;
      resolved.face = face;
      found = true;
    }
  }

  if (!found) {
    std::string wanted = Lower(spec);
    for (const auto& entry : AvailableFonts()) {
      if (Lower(entry.name) == wanted) {
        if (entry.kind == "bitmap") {
          resolved.is_bitmap = true;
          resolved.name = entry.name;
          resolved.path = entry.path;
        } else {
          std::wstring face;
          if (!LoadFontFaceFromFile(entry.path, &face)) {
            *err = "Could not load font " + entry.path.generic_string();
            return false;
          }
          resolved.is_bitmap = false;
          resolved.name = entry.name;
          resolved.path = entry.path;
          resolved.face = face;
        }
        found = true;
        break;
      }
    }
  }

  if (!found && !resolved.is_bitmap) {
    // Not a file stem: maybe an installed family name.
    std::wstring face;
    if (FindInstalledFamily(spec, &face)) {
      resolved.is_bitmap = false;
      resolved.name = spec;
      resolved.face = face;
      found = true;
    }
  }

  if (!found) {
    *err = "Font '" + spec +
           "' not found. Call list_text_fonts to see what is available, "
           "or pass a path to a .ttf/.otf file or to a bitmap font "
           "directory.";
    return false;
  }

  g_font_cache[spec] = resolved;
  *out = resolved;
  return true;
}

// ---------------------------------------------------------------------------
// Text shaping via GDI (port of fonts.py::shape / TrueTypeFont::layout)
// ---------------------------------------------------------------------------

struct TextBox {
  int advance_width = 0;
  int width = 0;
  int height = 0;
  int left = 0;    // ink x relative to pen origin
  int top = 0;     // ink y relative to baseline (negative = above)
  int bottom = 0;  // ink y relative to baseline
};

struct ShapedText {
  PointSet ink;  // (x from pen origin, y from baseline)
  TextBox metrics;
};

#ifdef _WIN32
// RAII wrapper for a top-down 32bpp DIB section + memory DC.
struct DibCtx {
  HDC hdc = nullptr;
  HBITMAP dib = nullptr;
  HGDIOBJ old_bmp = nullptr;
  void* bits = nullptr;
  int w = 0;
  int h = 0;

  bool Create(int width, int height) {
    w = width;
    h = height;
    hdc = CreateCompatibleDC(nullptr);
    if (!hdc)
      return false;
    BITMAPINFOHEADER bi{};
    bi.biSize = sizeof(bi);
    bi.biWidth = width;
    bi.biHeight = -height;  // top-down
    bi.biPlanes = 1;
    bi.biBitCount = 32;
    bi.biCompression = BI_RGB;
    dib = CreateDIBSection(hdc, reinterpret_cast<BITMAPINFO*>(&bi),
                           DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!dib) {
      DeleteDC(hdc);
      hdc = nullptr;
      return false;
    }
    old_bmp = SelectObject(hdc, dib);
    return true;
  }

  ~DibCtx() {
    if (hdc) {
      if (old_bmp)
        SelectObject(hdc, old_bmp);
      DeleteDC(hdc);
    }
    if (dib)
      DeleteObject(dib);
  }

  // Coverage of pixel (x, y): white text on black background, so the
  // red channel carries the grey coverage value.
  int Coverage(int x, int y) const {
    const uint8_t* px =
        static_cast<const uint8_t*>(bits) +
        (static_cast<size_t>(y) * static_cast<size_t>(w) +
         static_cast<size_t>(x)) * 4;
    return px[2];  // DIB is BGRA
  }
};
#endif

// Splits a UTF-16 string into per-codepoint strings (keeps surrogate
// pairs together), mirroring Python's per-character iteration.
std::vector<std::wstring> SplitCodepoints(const std::wstring& w) {
  std::vector<std::wstring> out;
  for (size_t i = 0; i < w.size();) {
    wchar_t c = w[i];
    if (c >= 0xD800 && c <= 0xDBFF && i + 1 < w.size() &&
        w[i + 1] >= 0xDC00 && w[i + 1] <= 0xDFFF) {
      out.push_back(w.substr(i, 2));
      i += 2;
    } else {
      out.push_back(w.substr(i, 1));
      ++i;
    }
  }
  return out;
}

// Rasterises `text` (UTF-8) with GDI. Ink coordinates run from the pen
// origin on x and from the baseline on y, matching fonts.py. Returns
// false and fills *err on failure.
bool ShapeTrueType(const ResolvedFont& font,
                   const std::string& text_utf8,
                   int size,
                   int letter_spacing,
                   bool antialias,
                   ShapedText* out,
                   std::string* err) {
#ifdef _WIN32
  if (size < 1) {
    *err = "size is a pixel height for TrueType fonts; must be >= 1";
    return false;
  }
  if (letter_spacing < 0) {
    *err = "letter_spacing must be >= 0";
    return false;
  }

  std::wstring wtext = Utf8ToWide(text_utf8);

  HFONT hfont = CreateFontW(
      -size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
      OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
      antialias ? ANTIALIASED_QUALITY : NONANTIALIASED_QUALITY,
      DEFAULT_PITCH | FF_DONTCARE, font.face.c_str());
  if (!hfont) {
    *err = "Could not create font '" + WideToUtf8(font.face) + "'";
    return false;
  }

  // Segments: the whole string at once (kerning preserved) when no
  // letter spacing is requested, else one segment per codepoint.
  std::vector<std::wstring> segments;
  if (letter_spacing == 0) {
    if (!wtext.empty())
      segments.push_back(wtext);
  } else {
    segments = SplitCodepoints(wtext);
  }

  DibCtx dib;
  HGDIOBJ old_font_probe = nullptr;
  bool ok = false;

  do {
    if (!dib.Create(8, 8))  // probe DC for metrics
      break;
    old_font_probe = SelectObject(dib.hdc, hfont);

    TEXTMETRICW tm{};
    if (!GetTextMetricsW(dib.hdc, &tm))
      break;
    int ascent = tm.tmAscent > 0 ? tm.tmAscent : size;
    int line_h = tm.tmHeight > 0 ? tm.tmHeight : size;

    // Per-segment advances and total advance width.
    int total_advance = 0;
    std::vector<int> advances;
    advances.reserve(segments.size());
    for (const auto& seg : segments) {
      SIZE sz{};
      if (!GetTextExtentPoint32W(dib.hdc, seg.c_str(),
                                 static_cast<int>(seg.size()), &sz))
        break;
      advances.push_back(sz.cx);
      total_advance += sz.cx;
    }
    if (advances.size() != segments.size())
      break;
    if (!segments.empty())
      total_advance += letter_spacing *
                       static_cast<int>(segments.size() - 1);
    if (total_advance < 0)
      total_advance = 0;

    // A GDI object can be selected into only one DC at a time: release
    // the probe DC before selecting the font into the canvas DC.
    SelectObject(dib.hdc, old_font_probe);
    old_font_probe = nullptr;

    // Same padding strategy as fonts.py::_raster.
    int pad = std::max(8, size);
    int width = std::max(1, total_advance) + pad * 2;
    int height = std::max(1, line_h) + pad * 2;
    if (width > 16384 || height > 16384) {
      *err = "Rendered text is too large (" + std::to_string(width) +
             "x" + std::to_string(height) + ")";
      break;
    }

    DibCtx canvas;
    if (!canvas.Create(width, height))
      break;
    // canvas.hdc is destroyed at the end of this block, which restores
    // its stock bitmap and deselects hfont before DeleteObject below.
    SelectObject(canvas.hdc, hfont);

    // White text on black; coverage is read from the red channel.
    SetBkMode(canvas.hdc, TRANSPARENT);
    SetTextColor(canvas.hdc, RGB(255, 255, 255));
    SetTextAlign(canvas.hdc, TA_LEFT | TA_BASELINE);
    if (canvas.bits)
      std::fill_n(static_cast<uint8_t*>(canvas.bits),
                  static_cast<size_t>(width) * height * 4, 0);

    int baseline_y = pad + ascent;
    int pen_x = pad;
    for (size_t i = 0; i < segments.size(); ++i) {
      ExtTextOutW(canvas.hdc, pen_x, baseline_y, 0, nullptr,
                  segments[i].c_str(),
                  static_cast<UINT>(segments[i].size()), nullptr);
      pen_x += advances[i] + letter_spacing;
    }

    int cutoff = antialias ? 1 : 128;
    PointSet ink;
    for (int py = 0; py < height; ++py) {
      for (int px = 0; px < width; ++px) {
        if (canvas.Coverage(px, py) >= cutoff)
          ink.insert({px - pad, py - baseline_y});
      }
    }

    ShapedText shaped;
    shaped.ink = std::move(ink);
    shaped.metrics.advance_width = total_advance;
    if (!shaped.ink.empty()) {
      int min_x = shaped.ink.begin()->first;
      int max_x = min_x, min_y = 0, max_y = 0;
      bool first = true;
      for (const auto& p : shaped.ink) {
        min_x = std::min(min_x, p.first);
        max_x = std::max(max_x, p.first);
        if (first) {
          min_y = max_y = p.second;
          first = false;
        } else {
          min_y = std::min(min_y, p.second);
          max_y = std::max(max_y, p.second);
        }
      }
      shaped.metrics.width = max_x - min_x + 1;
      shaped.metrics.height = max_y - min_y + 1;
      shaped.metrics.left = min_x;
      shaped.metrics.top = min_y;
      shaped.metrics.bottom = max_y;
    }
    *out = std::move(shaped);
    ok = true;
  } while (false);

  if (old_font_probe && dib.hdc)
    SelectObject(dib.hdc, old_font_probe);
  DeleteObject(hfont);
  if (!ok && err->empty())
    *err = "Could not rasterise text with font '" +
           WideToUtf8(font.face) + "'";
  return ok;
#else
  (void)font;
  (void)text_utf8;
  (void)size;
  (void)letter_spacing;
  (void)antialias;
  (void)out;
  *err = "draw_text/measure_text require Windows (GDI text rasterisation)";
  return false;
#endif
}

// Faux bold: grow right and down, port of fonts.py::_dilate.
PointSet DilateRightDown(const PointSet& ink, int passes) {
  PointSet cur = ink;
  for (int i = 0; i < passes; ++i) {
    PointSet next = cur;
    for (const auto& p : cur) {
      next.insert({p.first + 1, p.second});
      next.insert({p.first, p.second + 1});
    }
    cur = std::move(next);
  }
  return cur;
}

// Port of fonts.py::shape (TrueType branch + shared metrics/bold logic).
bool ShapeText(const ResolvedFont& font,
               const std::string& text,
               int size,
               int letter_spacing,
               int bold,
               bool antialias,
               ShapedText* out,
               std::string* err) {
  if (bold < 0) {
    *err = "bold must be >= 0";
    return false;
  }
  if (font.is_bitmap) {
    *err = "Bitmap sheet fonts (font.json) are not supported by this "
           "build; use a .ttf/.otf font instead.";
    return false;
  }
  if (!ShapeTrueType(font, text, size, letter_spacing, antialias, out,
                     err))
    return false;

  if (bold)
    out->ink = DilateRightDown(out->ink, bold);

  // Recompute metrics after dilation, mirroring fonts.py::shape.
  TextBox m;
  m.advance_width = out->metrics.advance_width + (out->ink.empty() ? 0 : bold);
  if (!out->ink.empty()) {
    int min_x = out->ink.begin()->first;
    int max_x = min_x, min_y = 0, max_y = 0;
    bool first = true;
    for (const auto& p : out->ink) {
      min_x = std::min(min_x, p.first);
      max_x = std::max(max_x, p.first);
      if (first) {
        min_y = max_y = p.second;
        first = false;
      } else {
        min_y = std::min(min_y, p.second);
        max_y = std::max(max_y, p.second);
      }
    }
    m.width = max_x - min_x + 1;
    m.height = max_y - min_y + 1;
    m.left = min_x;
    m.top = min_y;
    m.bottom = max_y;
  }
  out->metrics = m;
  return true;
}

// ---------------------------------------------------------------------------
// Anchor / stamp assembly (port of text.py::_text_origin + stamp build)
// ---------------------------------------------------------------------------

// Maps an anchor point to the pen origin the glyph run starts from.
// Ink x runs from the pen origin; ink y runs from the baseline.
std::pair<int, int> TextOrigin(const std::string& anchor,
                               int x,
                               int y,
                               const TextBox& m) {
  int width = m.width;
  int height = m.height;

  bool ends_right = anchor.size() >= 5 &&
                    anchor.compare(anchor.size() - 5, 5, "right") == 0;
  if (ends_right) {
    x -= width;
  } else if (anchor == "top" || anchor == "center" ||
             anchor == "bottom" || anchor == "baseline") {
    x -= width / 2;
  }
  int origin_x = x - m.left;

  auto starts_with = [&](const char* p) {
    return anchor.compare(0, std::strlen(p), p) == 0;
  };
  if (starts_with("baseline"))
    return {origin_x, y};
  if (starts_with("bottom"))
    y -= height;
  else if (anchor == "left" || anchor == "center" || anchor == "right")
    y -= height / 2;
  return {origin_x, y - m.top};
}

// 8-way (or 4-way) dilation used for the outline growth.
PointSet GrowOutline(const PointSet& outline, bool diagonal) {
  PointSet grown = outline;
  for (const auto& p : outline) {
    grown.insert({p.first - 1, p.second});
    grown.insert({p.first + 1, p.second});
    grown.insert({p.first, p.second - 1});
    grown.insert({p.first, p.second + 1});
    if (diagonal) {
      grown.insert({p.first - 1, p.second - 1});
      grown.insert({p.first + 1, p.second - 1});
      grown.insert({p.first - 1, p.second + 1});
      grown.insert({p.first + 1, p.second + 1});
    }
  }
  return grown;
}

bool ParseToolColor(const std::string& value,
                    const char* what,
                    Rgba* rgba,
                    std::string* message) {
  if (!ParseHexColor(value, &(*rgba)[0], &(*rgba)[1], &(*rgba)[2],
                     &(*rgba)[3])) {
    *message = std::string("Invalid ") + what + " value: " + value;
    return false;
  }
  return true;
}

// ---------------------------------------------------------------------------
// Lua emission: palette + horizontal runs painted via pset() (same
// script shape as PaintPixels in tools_draw_extra.cc).
// ---------------------------------------------------------------------------

struct Run {
  int y;
  int x0;
  int x1;
  int color_index;  // 1-based into the palette table
};

std::string BuildPaletteLua(const std::vector<Rgba>& palette) {
  std::string out;
  for (size_t i = 0; i < palette.size(); ++i) {
    if (i)
      out += ", ";
    out += "Color(" + std::to_string(palette[i][0]) + ", " +
           std::to_string(palette[i][1]) + ", " +
           std::to_string(palette[i][2]) + ", " +
           std::to_string(palette[i][3]) + ")";
  }
  return out;
}

// Builds horizontal runs over sprite-global pixels sorted by (y, x).
std::vector<Run> BuildRuns(const PixelMap& pixels,
                           const std::vector<Rgba>& palette) {
  auto index_of = [&](const Rgba& c) -> int {
    for (size_t i = 0; i < palette.size(); ++i)
      if (palette[i] == c)
        return static_cast<int>(i);
    return -1;
  };

  std::vector<Point> keys;
  keys.reserve(pixels.size());
  for (const auto& kv : pixels)
    keys.push_back(kv.first);
  std::sort(keys.begin(), keys.end(), [](const Point& a, const Point& b) {
    return a.second != b.second ? a.second < b.second : a.first < b.first;
  });

  std::vector<Run> runs;
  for (const Point& key : keys) {
    int x = key.first, y = key.second;
    const Rgba& c = pixels.at(key);
    if (!runs.empty() && runs.back().y == y &&
        runs.back().x1 == x - 1 &&
        palette[static_cast<size_t>(runs.back().color_index)] == c) {
      runs.back().x1 = x;
    } else {
      runs.push_back(Run{y, x, x, index_of(c)});
    }
  }
  return runs;
}

// ---------------------------------------------------------------------------
// Tool handlers
// ---------------------------------------------------------------------------

ToolResult ListTextFonts(const json11::Json& args) {
  (void)args;
  std::vector<FontEntry> found = AvailableFonts();
  if (found.empty())
    return Ok("No fonts found. Drop a .ttf into ~/.aseprite-mcp/fonts/.");

  std::string out;
  bool wrote_user = false;
  bool wrote_system = false;
  int system_count = 0;
  for (const auto& f : found)
    if (f.source == "system")
      ++system_count;

  for (const auto& f : found) {
    if (f.source == "user" && !wrote_user) {
      out += "User fonts (~/.aseprite-mcp/fonts):\n";
      wrote_user = true;
    }
    if (f.source == "system" && !wrote_system) {
      out += "System fonts (" + std::to_string(system_count) +
             ", all truetype):\n";
      wrote_system = true;
    }
    if (f.source == "user")
      out += "  " + f.name + "  [" + f.kind + "]\n";
    else
      out += "  " + f.name + "\n";
  }
  if (!out.empty() && out.back() == '\n')
    out.pop_back();
  return Ok(out);
}

// Shared shaping path for measure_text / draw_text: resolves the font
// spec and shapes the "text" argument.
bool ResolveAndShape(const json11::Json& args,
                     ShapedText* shaped,
                     std::string* err) {
  std::string text = ArgString(args, "text");
  std::string font_spec = ArgString(args, "font");
  int size = ArgInt(args, "size", 1);
  int letter_spacing = ArgInt(args, "letter_spacing", 0);
  int bold = ArgInt(args, "bold", 0);
  bool antialias = ArgBool(args, "antialias", false);

  ResolvedFont font;
  if (!LoadFont(font_spec, &font, err))
    return false;
  return ShapeText(font, text, size, letter_spacing, bold, antialias,
                   shaped, err);
}

ToolResult MeasureText(const json11::Json& args) {
  ShapedText shaped;
  std::string err;
  if (!ResolveAndShape(args, &shaped, &err))
    return Err("ERROR: " + err);

  const TextBox& m = shaped.metrics;
  return Ok("width=" + std::to_string(m.width) +
            " height=" + std::to_string(m.height) +
            " advance_width=" + std::to_string(m.advance_width) +
            " above_baseline=" + std::to_string(-m.top) +
            " below_baseline=" + std::to_string(m.bottom + 1) +
            " left_bearing=" + std::to_string(m.left));
}

ToolResult DrawText(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  std::string text = ArgString(args, "text");
  int x = ArgInt(args, "x");
  int y = ArgInt(args, "y");
  std::string font_spec = ArgString(args, "font");
  int size = ArgInt(args, "size", 1);
  std::string color = ArgString(args, "color", "#FFFFFF");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index", 1);
  std::string anchor = ArgString(args, "anchor", "topleft");
  int letter_spacing = ArgInt(args, "letter_spacing", 0);
  int bold = ArgInt(args, "bold", 0);
  std::string outline_color = ArgString(args, "outline_color");
  int outline_width = ArgInt(args, "outline_width", 1);
  bool outline_diagonal = ArgBool(args, "outline_diagonal", true);
  std::string shadow_color = ArgString(args, "shadow_color");
  int shadow_dx = ArgInt(args, "shadow_dx", 1);
  int shadow_dy = ArgInt(args, "shadow_dy", 1);
  bool antialias = ArgBool(args, "antialias", false);
  bool create_if_missing = ArgBool(args, "create_if_missing", true);

  if (!IsAnchor(anchor)) {
    std::string list;
    for (size_t i = 0; i < sizeof(kAnchorsSorted) / sizeof(kAnchorsSorted[0]);
         ++i) {
      if (i)
        list += ", ";
      list += kAnchorsSorted[i];
    }
    return Err("Invalid anchor '" + anchor +
               "'. Expected one of: " + list);
  }

  Rgba fill{}, outline_rgba{}, shadow_rgba{};
  std::string msg;
  if (!ParseToolColor(color, "color", &fill, &msg))
    return Err(msg);
  bool has_outline = !outline_color.empty();
  if (has_outline &&
      !ParseToolColor(outline_color, "outline_color", &outline_rgba, &msg))
    return Err(msg);
  bool has_shadow = !shadow_color.empty();
  if (has_shadow &&
      !ParseToolColor(shadow_color, "shadow_color", &shadow_rgba, &msg))
    return Err(msg);

  ResolvedFont font;
  std::string shape_err;
  if (!LoadFont(font_spec, &font, &shape_err))
    return Err("ERROR: " + shape_err);

  ShapedText shaped;
  if (!ShapeText(font, text, size, letter_spacing, bold, antialias,
                 &shaped, &shape_err))
    return Err("ERROR: " + shape_err);

  const PointSet& ink = shaped.ink;
  if (ink.empty())
    return Ok("OK: nothing to draw (text has no visible glyphs)");

  // Build the stamp layers back to front, exactly like text.py.
  PointSet outline;
  if (has_outline) {
    outline = ink;
    for (int i = 0; i < std::max(1, outline_width); ++i)
      outline = GrowOutline(outline, outline_diagonal);
    for (const auto& p : ink)
      outline.erase(p);
  }
  PointSet shadow;
  if (has_shadow) {
    for (const auto& p : ink)
      shadow.insert({p.first + shadow_dx, p.second + shadow_dy});
    for (const auto& p : ink)
      shadow.erase(p);
    for (const auto& p : outline)
      shadow.erase(p);
  }

  PointSet everything = ink;
  everything.insert(outline.begin(), outline.end());
  everything.insert(shadow.begin(), shadow.end());

  int min_x = everything.begin()->first;
  int max_x = min_x, min_y = everything.begin()->second,
      max_y = min_y;
  for (const auto& p : everything) {
    min_x = std::min(min_x, p.first);
    max_x = std::max(max_x, p.first);
    min_y = std::min(min_y, p.second);
    max_y = std::max(max_y, p.second);
  }
  int stamp_w = max_x - min_x + 1;
  int stamp_h = max_y - min_y + 1;

  // The anchor resolves against the glyph box alone so outline/shadow
  // never shift where the letters land.
  auto origin = TextOrigin(anchor, x, y, shaped.metrics);
  int origin_x = origin.first;
  int origin_y = origin.second;

  // Sprite-global stamp pixels; groups are disjoint by construction.
  PixelMap stamp;
  auto blit = [&](const PointSet& group, const Rgba& rgba) {
    for (const auto& p : group)
      stamp[{origin_x + p.first, origin_y + p.second}] = rgba;
  };
  if (has_shadow)
    blit(shadow, shadow_rgba);
  if (has_outline)
    blit(outline, outline_rgba);
  blit(ink, fill);

  // Palette in first-use order + horizontal runs.
  std::vector<Rgba> palette;
  for (const auto& kv : stamp) {
    bool seen = false;
    for (const auto& c : palette)
      if (c == kv.second) {
        seen = true;
        break;
      }
    if (!seen)
      palette.push_back(kv.second);
  }
  std::vector<Run> runs = BuildRuns(stamp, palette);

  std::string palette_lua = BuildPaletteLua(palette);
  std::string runs_lua;
  for (const Run& run : runs) {
    runs_lua += "{" + std::to_string(run.y) + ", " +
                std::to_string(run.x0) + ", " + std::to_string(run.x1) +
                ", " + std::to_string(run.color_index + 1) + "},\n";
  }

  // Layer lookup, port of text.py's layer_lookup / create_layer blocks.
  std::string layer_lookup;
  std::string create_layer;
  if (!layer_name.empty()) {
    layer_lookup = "local target = find_layer(spr, \"" +
                   LuaEscape(layer_name) + "\")\n";
    create_layer =
        "    if not target then\n"
        "        if not " +
        std::string(create_if_missing ? "true" : "false") +
        " then print(\"ERROR:Layer not found\") return end\n"
        "        target = spr:newLayer()\n"
        "        target.name = \"" + LuaEscape(layer_name) + "\"\n"
        "    end\n";
  } else {
    layer_lookup = "local target = app.activeLayer or spr.layers[1]\n";
    create_layer =
        "    if not target then print(\"ERROR:No layer to draw on\") "
        "return end\n";
  }

  // All Lua below is plain "..." literals concatenated with std::string;
  // no raw-string splices.
  std::string script =
      std::string(kNormalizeCelLua) + "\n" +
      std::string(kPSetLua) + "\n" +
      std::string(kFindLayerLua) +
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "local idx = " + std::to_string(frame_index) + "\n"
      "if idx < 1 or idx > #spr.frames then print(\"ERROR:Frame index "
      "out of range\") return end\n"
      "\n" +
      layer_lookup +
      "\napp.transaction(function()\n" +
      create_layer +
      "    local cel = normalize_cel(spr, target, spr.frames[idx], "
      "true)\n"
      "    if not cel then print(\"ERROR:No cel at that layer/frame\") "
      "return end\n"
      "    local img = cel.image\n"
      "    local palette = { " + palette_lua + " }\n"
      "    -- {y, x_first, x_last, palette index}, sprite-global\n"
      "    local runs = {\n" +
      runs_lua +
      "}\n"
      "    for _, run in ipairs(runs) do\n"
      "        local color = palette[run[4]]\n"
      "        for px = run[2], run[3] do\n"
      "            pset(img, px, run[1], color)\n"
      "        end\n"
      "    end\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  ProcessResult r =
      AsepriteProcess::RunLuaScriptChecked(script, filename, 0);
  if (!r.success)
    return Err("Error drawing text: " +
               (r.error.empty() ? r.output : r.error));

  int blit_x = origin_x + min_x;
  int blit_y = origin_y + min_y;
  return Ok("Drew '" + text + "' at (" + std::to_string(blit_x) + ", " +
            std::to_string(blit_y) + "), text box " +
            std::to_string(shaped.metrics.width) + "x" +
            std::to_string(shaped.metrics.height) + ", stamp " +
            std::to_string(stamp_w) + "x" + std::to_string(stamp_h));
}

}  // namespace

void RegisterTextTools(ToolRegistry* registry) {
  registry->Add(
      "list_text_fonts",
      "List fonts that draw_text can use: bitmap sprite-sheet fonts and "
      ".ttf/.otf files under ~/.aseprite-mcp/fonts plus TrueType fonts "
      "found in the system font directories.",
      MakeSchema({}, {}),
      ListTextFonts);

  registry->Add(
      "measure_text",
      "Measure text without drawing it. Returns width, height, "
      "advance_width and the ink extents above/below the baseline.",
      MakeSchema({{"text", SchemaProp("string", "The string to measure")},
                  {"font", SchemaProp(
                               "string",
                               "Font name from list_text_fonts, or a path "
                               "to a .ttf/.otf or bitmap font directory")},
                  {"size", SchemaProp(
                              "integer",
                              "Pixel size for TrueType fonts; integer "
                              "scale factor for bitmap fonts")},
                  {"letter_spacing", SchemaProp(
                                         "integer",
                                         "Extra pixels between glyphs")},
                  {"bold", SchemaProp(
                               "integer",
                               "Faux-bold passes; each grows strokes by "
                               "1px")},
                  {"antialias", SchemaProp(
                                   "boolean",
                                   "Keep greyscale edges instead of hard "
                                   "pixels")}},
                 {"text", "font"}),
      MeasureText);

  registry->Add(
      "draw_text",
      "Draw text onto a sprite. Glyphs are rasterised outside Aseprite "
      "(Win32 GDI) and painted in, because the Lua API has no text "
      "drawing of its own.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"text", SchemaProp("string", "String to draw")},
                  {"x", SchemaProp("integer", "X coordinate of the anchor")},
                  {"y", SchemaProp("integer", "Y coordinate of the anchor")},
                  {"font", SchemaProp(
                               "string",
                               "Font name from list_text_fonts, or a path "
                               "to a .ttf/.otf file")},
                  {"size", SchemaProp("integer", "Pixel size")},
                  {"color", SchemaProp("string", "#RRGGBB or #RRGGBBAA")},
                  {"layer_name", SchemaProp(
                                     "string",
                                     "Layer to draw on; active/first layer "
                                     "if omitted")},
                  {"frame_index", SchemaProp(
                                      "integer",
                                      "Frame index starting at 1")},
                  {"anchor", SchemaProp(
                                 "string",
                                 "topleft|top|topright|left|center|right|"
                                 "bottomleft|bottom|bottomright|"
                                 "baselineleft|baseline|baselineright")},
                  {"letter_spacing", SchemaProp("integer",
                                                "Extra pixels between glyphs")},
                  {"bold", SchemaProp("integer", "Faux-bold passes")},
                  {"outline_color", SchemaProp("string",
                                               "Outline colour hex")},
                  {"outline_width", SchemaProp("integer",
                                               "Outline thickness in px")},
                  {"outline_diagonal", SchemaProp(
                                           "boolean",
                                           "Include diagonal neighbours")},
                  {"shadow_color", SchemaProp("string",
                                              "Drop shadow colour hex")},
                  {"shadow_dx", SchemaProp("integer", "Shadow X offset")},
                  {"shadow_dy", SchemaProp("integer", "Shadow Y offset")},
                  {"antialias", SchemaProp("boolean",
                                           "Keep greyscale edges")},
                  {"create_if_missing", SchemaProp(
                                            "boolean",
                                            "Create layer/cel if absent")}},
                 {"filename", "text", "x", "y", "font"}),
      DrawText);
}

}  // namespace aseprite_mcp

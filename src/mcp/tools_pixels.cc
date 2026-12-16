// Aseprite MCP server (C++)
// Copyright (C) 2026  Igara Studio S.A.
//
// This program is distributed under the terms of
// the End-User License Agreement for Aseprite.

#include <algorithm>
#include <array>
#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "aseprite_process.h"
#include "json11.hpp"
#include "lua.h"
#include "src/mcp/tool_args.h"
#include "src/mcp/tool_registry.h"

namespace aseprite_mcp {
namespace {

using Rgba = std::array<int, 4>;
using PixelMap = std::map<std::pair<int, int>, Rgba>;

constexpr int kReadRowsMaxPixels = 128 * 128;

// Legend characters for read_rows, in assignment order. "." is reserved
// for transparent (port of the reference implementation).
const char kRowSymbols[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789"
    "#$%&*+-=@^~!?:;<>/|_()[]{}";

struct Row {
  std::string text;
};

// Horizontal runs of one colour: (y, x_first, x_last, palette index).
struct Run {
  int y;
  int x0;
  int x1;
  int color_index;
};

std::vector<Run> BuildRuns(const PixelMap& pixels,
                           const std::vector<Rgba>& palette) {
  auto index_of = [&](const Rgba& c) -> int {
    for (size_t i = 0; i < palette.size(); ++i)
      if (palette[i] == c)
        return static_cast<int>(i);
    return -1;
  };

  std::vector<std::pair<int, int>> keys;
  keys.reserve(pixels.size());
  for (const auto& kv : pixels)
    keys.push_back(kv.first);
  std::sort(keys.begin(), keys.end(),
            [](const auto& a, const auto& b) {
              return a.second != b.second ? a.second < b.second
                                          : a.first < b.first;
            });

  std::vector<Run> runs;
  for (const auto& key : keys) {
    int x = key.first, y = key.second;
    const Rgba& c = pixels.at(key);
    int idx = index_of(c);
    if (!runs.empty() && runs.back().y == y &&
        runs.back().x1 == x - 1 &&
        palette[static_cast<size_t>(runs.back().color_index)] == c) {
      runs.back().x1 = x;
    } else {
      runs.push_back(Run{y, x, x, idx});
    }
  }
  return runs;
}

// 1 px outline (sides only) around the opaque pixels, outside the set.
PixelMap OutlineOf(const PixelMap& pixels, const Rgba& rgba) {
  PixelMap edge;
  for (const auto& kv : pixels) {
    if (kv.second[3] == 0)
      continue;
    static const int kDx[4] = {-1, 1, 0, 0};
    static const int kDy[4] = {0, 0, -1, 1};
    for (int d = 0; d < 4; ++d) {
      std::pair<int, int> n{kv.first.first + kDx[d],
                            kv.first.second + kDy[d]};
      if (pixels.find(n) == pixels.end())
        edge[n] = rgba;
    }
  }
  return edge;
}

// Puts sprite-global pixels on a layer/frame in one aseprite run.
// Pixels go out as horizontal runs of one colour; off-canvas ones are
// dropped by pset in Lua.
ProcessResult PaintPixels(const std::string& filename,
                          const std::string& layer_name,
                          int frame_index,
                          const PixelMap& pixels,
                          bool create_if_missing) {
  // Unique colours in first-use order.
  std::vector<Rgba> palette;
  for (const auto& kv : pixels) {
    bool seen = false;
    for (const auto& c : palette)
      if (c == kv.second) {
        seen = true;
        break;
      }
    if (!seen)
      palette.push_back(kv.second);
  }

  std::string palette_lua;
  for (size_t i = 0; i < palette.size(); ++i) {
    if (i)
      palette_lua += ", ";
    palette_lua += "Color(" + std::to_string(palette[i][0]) + ", " +
                   std::to_string(palette[i][1]) + ", " +
                   std::to_string(palette[i][2]) + ", " +
                   std::to_string(palette[i][3]) + ")";
  }

  std::string runs_lua;
  for (const Run& run : BuildRuns(pixels, palette)) {
    runs_lua += "{" + std::to_string(run.y) + ", " +
                std::to_string(run.x0) + ", " + std::to_string(run.x1) +
                ", " + std::to_string(run.color_index + 1) + "},\n";
  }

  std::string script =
      std::string(kNormalizeCelLua) + "\n" + kPSetLua + "\n" +
      kFindLayerLua + R"LUA(
local spr = app.activeSprite
if not spr then print("ERROR:No active sprite") return end

local idx = )LUA" + std::to_string(frame_index) + R"LUA(
if idx < 1 or idx > #spr.frames then print("ERROR:Frame index out of range") return end

local target = find_layer(spr, ")LUA" + LuaEscape(layer_name) + R"LUA(")
if not target then print("ERROR:Layer not found") return end

local palette = { )LUA" + palette_lua + R"LUA( }
-- {y, x_first, x_last, palette index}, sprite-global
local runs = {
)LUA" + runs_lua + R"LUA(}

app.transaction(function()
    app.activeLayer = target
    app.activeFrame = spr.frames[idx]
    local cel = normalize_cel(spr, target, spr.frames[idx], )LUA" +
      std::string(create_if_missing ? "true" : "false") + R"LUA()
    if not cel then print("ERROR:No cel at that layer/frame") return end
    local img = cel.image
    for _, run in ipairs(runs) do
        local color = palette[run[4]]
        for px = run[2], run[3] do
            pset(img, px, run[1], color)
        end
    end
end)

spr:saveAs(spr.filename)
print("OK")
)LUA";

  return AsepriteProcess::RunLuaScriptChecked(script, filename, 0);
}

// Lua preamble shared by the composite read tools: renders frame n of
// the (cloned, flattened) sprite honouring layer visibility.
std::string RenderSourceLua(const std::string& layer_name) {
  return "local source = spr\n"
         "if \"" + LuaEscape(layer_name) + "\" ~= \"\" then\n"
         "    source = Sprite(spr)\n"
         "    local target = find_layer(source, \"" +
         LuaEscape(layer_name) + "\")\n"
         "    if not target then print(\"ERROR:Layer not found\") return end\n"
         "    isolate_layer(source.layers, target)\n"
         "end\n"
         "local function render_frame(frame_idx)\n"
         "    local img = Image(source.width, source.height, ColorMode.RGB)\n"
         "    img:drawSprite(source, frame_idx)\n"
         "    return img\n"
         "end\n";
}

ToolResult DrawRows(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index", 1);
  int x = ArgInt(args, "x");
  int y = ArgInt(args, "y");
  bool create_if_missing = ArgBool(args, "create_if_missing", true);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  std::vector<std::string> rows;
  if (args.is_object()) {
    auto it = args.object_items().find("rows");
    if (it != args.object_items().end() &&
        it->second.type() == json11::Json::ARRAY)
      for (const auto& v : it->second.array_items())
        if (v.type() == json11::Json::STRING)
          rows.push_back(v.string_value());
  }
  if (rows.empty())
    return Err("Invalid rows: give at least one row");

  size_t width = rows[0].size();
  for (size_t i = 0; i < rows.size(); ++i) {
    if (rows[i].size() != width)
      return Err("Invalid rows: row " + std::to_string(i + 1) + " is " +
                 std::to_string(rows[i].size()) +
                 " characters wide but row 1 is " + std::to_string(width) +
                 "; all rows must be the same width");
  }

  // legend: single character -> hex colour.
  std::map<char, Rgba> colors;
  if (args.is_object()) {
    auto it = args.object_items().find("legend");
    if (it != args.object_items().end() &&
        it->second.type() == json11::Json::OBJECT) {
      for (const auto& kv : it->second.object_items()) {
        if (kv.first.size() != 1)
          return Err("Invalid legend key: keys must be single characters");
        if (kv.second.type() != json11::Json::STRING)
          continue;
        const std::string& value = kv.second.string_value();
        if (value.empty())
          continue;
        Rgba rgba{};
        if (!ParseHexColor(value, &rgba[0], &rgba[1], &rgba[2], &rgba[3]))
          return Err("Invalid color value for '" + kv.first + "': " + value);
        colors[kv.first[0]] = rgba;
      }
    }
  }

  Rgba outline_rgba{};
  bool has_outline = false;
  if (args.is_object()) {
    auto it = args.object_items().find("outline");
    if (it != args.object_items().end() &&
        it->second.type() == json11::Json::STRING &&
        !it->second.string_value().empty()) {
      if (!ParseHexColor(it->second.string_value(), &outline_rgba[0],
                         &outline_rgba[1], &outline_rgba[2],
                         &outline_rgba[3]))
        return Err("Invalid color value: " + it->second.string_value());
      has_outline = true;
    }
  }

  PixelMap pixels;
  std::map<char, int> unknown;
  for (size_t r = 0; r < rows.size(); ++r) {
    for (size_t c = 0; c < width; ++c) {
      char ch = rows[r][c];
      auto it = colors.find(ch);
      if (it != colors.end()) {
        pixels[{x + static_cast<int>(c), y + static_cast<int>(r)}] =
            it->second;
      } else if (ch != '.' && ch != ' ') {
        unknown[ch]++;
      }
    }
  }
  if (pixels.empty())
    return Err("Invalid rows: nothing to draw; every character is '.' or "
               "missing from the legend");

  PixelMap all = pixels;
  if (has_outline) {
    PixelMap edge = OutlineOf(pixels, outline_rgba);
    for (const auto& kv : edge)
      all[kv.first] = kv.second;
  }

  ProcessResult r = PaintPixels(filename, layer_name, frame_index, all,
                                create_if_missing);
  if (!r.success)
    return Err("Failed to draw rows: " +
               (r.error.empty() ? r.output : r.error));

  std::string msg = "Drew " + std::to_string(pixels.size()) + " pixels (" +
                    std::to_string(width) + "x" +
                    std::to_string(rows.size()) + " rows at " +
                    std::to_string(x) + "," + std::to_string(y) + ")";
  if (has_outline)
    msg += " and a " + std::to_string(all.size() - pixels.size()) +
           " px outline";
  msg += " on '" + layer_name + "' frame " +
         std::to_string(frame_index) + " in " + filename;
  if (!unknown.empty()) {
    msg += ". Skipped characters missing from the legend: ";
    bool first = true;
    for (const auto& kv : unknown) {
      if (!first)
        msg += ", ";
      first = false;
      msg += "'" + std::string(1, kv.first) + "' (" +
             std::to_string(kv.second) + " px)";
    }
  }
  return Ok(msg);
}

// Reads RGBA pixels of a frame (composited, or of one layer when named)
// via ROW: lines of 8-hex-digit cells. Returns false on failure.
bool ReadPixels(const std::string& filename,
                int frame_index,
                const std::string& layer_name,
                int x,
                int y,
                int w,
                int h,
                std::vector<std::vector<Rgba>>* rows,
                std::string* error) {
  std::string script = std::string(kFindLayerLua) + "\n" +
                       kIsolateLayerLua + R"LUA(
local spr = app.activeSprite
if not spr then print("ERROR:No active sprite") return end
local idx = )LUA" + std::to_string(frame_index) + R"LUA(
if idx < 1 or idx > #spr.frames then print("ERROR:Frame index out of range") return end
)LUA" + RenderSourceLua(layer_name) + R"LUA(
local img = render_frame(idx)
local x0, y0, w, h = )LUA" + std::to_string(x) + ", " + std::to_string(y) +
      ", " + std::to_string(w) + ", " + std::to_string(h) + R"LUA(
if w == 0 then x0, y0, w, h = 0, 0, img.width, img.height end
print(string.format("ORIGIN:%d,%d", x0, y0))
local pc = app.pixelColor
for py = y0, y0 + h - 1 do
    local cells = {}
    for px = x0, x0 + w - 1 do
        local cell = "."
        if px >= 0 and py >= 0 and px < img.width and py < img.height then
            local v = img:getPixel(px, py)
            local a = pc.rgbaA(v)
            if a > 0 then
                cell = string.format("%02x%02x%02x%02x", pc.rgbaR(v), pc.rgbaG(v), pc.rgbaB(v), a)
            end
        end
        cells[#cells + 1] = cell
    end
    print("ROW:" .. table.concat(cells, " "))
end
)LUA";

  ProcessResult r =
      AsepriteProcess::RunLuaScriptChecked(script, filename, 0);
  if (!r.success) {
    *error = r.error.empty() ? r.output : r.error;
    return false;
  }

  rows->clear();
  for (const auto& line : SplitLines(r.output)) {
    if (line.rfind("ROW:", 0) != 0)
      continue;
    std::vector<Rgba> row;
    size_t pos = 4;
    while (pos <= line.size()) {
      size_t space = line.find(' ', pos);
      std::string cell = line.substr(
          pos, space == std::string::npos ? std::string::npos
                                          : space - pos);
      if (cell == ".") {
        row.push_back(Rgba{0, 0, 0, 0});
      } else if (cell.size() == 8) {
        auto hex = [](const std::string& s) -> int {
          return std::stoi(s, nullptr, 16);
        };
        row.push_back(Rgba{hex(cell.substr(0, 2)), hex(cell.substr(2, 2)),
                           hex(cell.substr(4, 2)), hex(cell.substr(6, 2))});
      }
      if (space == std::string::npos)
        break;
      pos = space + 1;
    }
    rows->push_back(row);
  }
  if (rows->empty()) {
    *error = "No pixel data returned";
    return false;
  }
  return true;
}

ToolResult ReadRows(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  int x = ArgInt(args, "x");
  int y = ArgInt(args, "y");
  int width = ArgInt(args, "width");
  int height = ArgInt(args, "height");
  int frame_index = ArgInt(args, "frame_index", 1);
  std::string layer_name = ArgString(args, "layer_name");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (width <= 0 || height <= 0)
    return Err("Width and height must be > 0");
  if (width * height > kReadRowsMaxPixels)
    return Err("Region is " + std::to_string(width) + "x" +
               std::to_string(height) + " = " +
               std::to_string(width * height) +
               " pixels; read at most " +
               std::to_string(kReadRowsMaxPixels) +
               " at a time (e.g. 128x128), in parts");

  std::vector<std::vector<Rgba>> pixels;
  std::string error;
  if (!ReadPixels(filename, frame_index, layer_name, x, y, width, height,
                  &pixels, &error))
    return Err("Failed to read pixels: " + error);

  // Map distinct colours to legend characters in first-seen order.
  std::map<Rgba, char> chars;
  size_t symbol_count = 0;
  json11::Json::array row_strings;
  json11::Json::object legend;

  for (const auto& row : pixels) {
    std::string text;
    for (const Rgba& c : row) {
      if (c[3] == 0) {
        text += '.';
        continue;
      }
      auto it = chars.find(c);
      if (it == chars.end()) {
        if (symbol_count >= sizeof(kRowSymbols) - 1)
          return Err("The region has more colours than the legend "
                     "supports; read a smaller region");
        char ch = kRowSymbols[symbol_count++];
        chars[c] = ch;
        char hex[16];
        std::snprintf(hex, sizeof(hex), "#%02X%02X%02X", c[0], c[1], c[2]);
        std::string color(hex);
        if (c[3] != 255) {
          char alpha[8];
          std::snprintf(alpha, sizeof(alpha), "%02X", c[3]);
          color += alpha;
        }
        legend[std::string(1, ch)] = color;
        it = chars.find(c);
      }
      text += it->second;
    }
    row_strings.push_back(text);
  }

  json11::Json::object result;
  result["x"] = x;
  result["y"] = y;
  result["width"] = width;
  result["height"] = height;
  result["rows"] = row_strings;
  result["legend"] = legend;
  return ToolResult{false, json11::Json(result).dump()};
}

ToolResult GetPixelColor(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  int x = ArgInt(args, "x");
  int y = ArgInt(args, "y");
  int frame_index = ArgInt(args, "frame_index", 1);
  std::string layer_name = ArgString(args, "layer_name");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  std::string safe_layer = LuaEscape(layer_name);
  std::string script = R"LUA(
local spr = app.activeSprite
if not spr then print("ERROR:No active sprite") return end

local idx = )LUA" + std::to_string(frame_index) + R"LUA(
if idx < 1 or idx > #spr.frames then print("ERROR:Frame index out of range") return end

local cel = nil
if ")LUA" + safe_layer + R"LUA(" ~= "" then
)LUA" + kFindLayerLua + R"LUA(
    local target = find_layer(spr, ")LUA" + safe_layer + R"LUA(")
    if not target then print("ERROR:Layer not found") return end
    cel = target:cel(spr.frames[idx])
    if not cel then print("ERROR:No cel at that layer/frame") return end
else
    app.activeFrame = spr.frames[idx]
    cel = app.activeCel
    if not cel then print("ERROR:No active cel") return end
end

local img = cel.image
local cx = )LUA" + std::to_string(x) + " - cel.position.x\n"
      "local cy = " + std::to_string(y) + " - cel.position.y\n"
      R"LUA(local r, g, b, a = 0, 0, 0, 0
if cx >= 0 and cy >= 0 and cx < img.width and cy < img.height then
    local px_val = img:getPixel(cx, cy)
    r = app.pixelColor.rgbaR(px_val)
    g = app.pixelColor.rgbaG(px_val)
    b = app.pixelColor.rgbaB(px_val)
    a = app.pixelColor.rgbaA(px_val)
end
print(string.format("PIXEL:%d,%d,%d,%d", r, g, b, a))
)LUA";

  ProcessResult res =
      AsepriteProcess::RunLuaScript(script, filename, 0);
  if (!res.success)
    return Err("Failed to read pixel: " +
               (res.error.empty() ? res.output : res.error));
  for (const auto& line : SplitLines(res.output)) {
    if (line.rfind("ERROR:", 0) == 0)
      return Err("Failed to read pixel: " + line.substr(6));
    if (line.rfind("PIXEL:", 0) == 0) {
      std::vector<int> parts;
      size_t pos = 6;
      while (pos <= line.size()) {
        size_t comma = line.find(',', pos);
        parts.push_back(std::stoi(line.substr(
            pos, comma == std::string::npos ? std::string::npos
                                            : comma - pos)));
        if (comma == std::string::npos)
          break;
        pos = comma + 1;
      }
      if (parts.size() == 4) {
        char hex[8];
        std::snprintf(hex, sizeof(hex), "#%02x%02x%02x", parts[0], parts[1],
                      parts[2]);
        return Ok(std::string(hex) + " (r=" + std::to_string(parts[0]) +
                   ", g=" + std::to_string(parts[1]) +
                   ", b=" + std::to_string(parts[2]) +
                   ", a=" + std::to_string(parts[3]) + ")");
      }
    }
  }
  return Err("No pixel data returned");
}

ToolResult GetPixelsRect(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  int x = ArgInt(args, "x");
  int y = ArgInt(args, "y");
  int width = ArgInt(args, "width");
  int height = ArgInt(args, "height");
  int frame_index = ArgInt(args, "frame_index", 1);
  std::string layer_name = ArgString(args, "layer_name");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (width <= 0 || height <= 0)
    return Err("Width and height must be > 0");

  int x_end = x + width - 1;
  int y_end = y + height - 1;
  std::string safe_layer = LuaEscape(layer_name);
  std::string script = R"LUA(
local spr = app.activeSprite
if not spr then print("ERROR:No active sprite") return end

local idx = )LUA" + std::to_string(frame_index) + R"LUA(
if idx < 1 or idx > #spr.frames then print("ERROR:Frame index out of range") return end

local cel = nil
if ")LUA" + safe_layer + R"LUA(" ~= "" then
)LUA" + kFindLayerLua + R"LUA(
    local target = find_layer(spr, ")LUA" + safe_layer + R"LUA(")
    if not target then print("ERROR:Layer not found") return end
    cel = target:cel(spr.frames[idx])
    if not cel then print("ERROR:No cel at that layer/frame") return end
else
    app.activeFrame = spr.frames[idx]
    cel = app.activeCel
    if not cel then print("ERROR:No active cel") return end
end

local img = cel.image
local ox = cel.position.x
local oy = cel.position.y
local iw = img.width
local ih = img.height

for py = )LUA" + std::to_string(y) + ", " + std::to_string(y_end) + R"LUA( do
    for px = )LUA" + std::to_string(x) + ", " + std::to_string(x_end) + R"LUA( do
        local cx = px - ox
        local cy = py - oy
        local r, g, b, a = 0, 0, 0, 0
        if cx >= 0 and cy >= 0 and cx < iw and cy < ih then
            local px_val = img:getPixel(cx, cy)
            r = app.pixelColor.rgbaR(px_val)
            g = app.pixelColor.rgbaG(px_val)
            b = app.pixelColor.rgbaB(px_val)
            a = app.pixelColor.rgbaA(px_val)
        end
        print(string.format("PIXEL:%d,%d,%d,%d,%d,%d", px, py, r, g, b, a))
    end
end
)LUA";

  ProcessResult res =
      AsepriteProcess::RunLuaScript(script, filename, 0);
  if (!res.success)
    return Err("Failed to read pixels: " +
               (res.error.empty() ? res.output : res.error));

  json11::Json::array pixels;
  for (const auto& line : SplitLines(res.output)) {
    if (line.rfind("ERROR:", 0) == 0)
      return Err("Failed to read pixels: " + line.substr(6));
    if (line.rfind("PIXEL:", 0) != 0)
      continue;
    std::vector<int> parts;
    size_t pos = 6;
    while (pos <= line.size()) {
      size_t comma = line.find(',', pos);
      parts.push_back(std::stoi(line.substr(
          pos, comma == std::string::npos ? std::string::npos
                                          : comma - pos)));
      if (comma == std::string::npos)
        break;
      pos = comma + 1;
    }
    if (parts.size() == 6) {
      char hex[8];
      std::snprintf(hex, sizeof(hex), "#%02x%02x%02x", parts[2], parts[3],
                    parts[4]);
      json11::Json::object px;
      px["x"] = parts[0];
      px["y"] = parts[1];
      px["hex"] = hex;
      px["r"] = parts[2];
      px["g"] = parts[3];
      px["b"] = parts[4];
      px["a"] = parts[5];
      pixels.push_back(px);
    }
  }
  if (pixels.empty())
    return Err("No pixel data returned");
  return ToolResult{false, json11::Json(pixels).dump()};
}

ToolResult GetCompositePixel(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  int x = ArgInt(args, "x");
  int y = ArgInt(args, "y");
  int frame_index = ArgInt(args, "frame_index", 1);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  std::string script = std::string(kFlattenFrameLua) + R"LUA(
local spr = app.activeSprite
if not spr then print("ERROR:No active sprite") return end
local idx = )LUA" + std::to_string(frame_index) + R"LUA(
if idx < 1 or idx > #spr.frames then print("ERROR:Frame index out of range") return end
local clone = Sprite(spr)
clone:flatten()
local img = flatten_frame(clone, idx, nil)
local r, g, b, a = 0, 0, 0, 0
if )LUA" + std::to_string(x) + " >= 0 and " + std::to_string(y) +
      " >= 0 and " + std::to_string(x) + " < img.width and " +
      std::to_string(y) + " < img.height then\n"
      "    local pv = img:getPixel(" + std::to_string(x) + ", " +
      std::to_string(y) + ")\n"
      R"LUA(    r = app.pixelColor.rgbaR(pv)
    g = app.pixelColor.rgbaG(pv)
    b = app.pixelColor.rgbaB(pv)
    a = app.pixelColor.rgbaA(pv)
end
print(string.format("PIXEL:%d,%d,%d,%d", r, g, b, a))
)LUA";

  ProcessResult res =
      AsepriteProcess::RunLuaScript(script, filename, 0);
  if (!res.success)
    return Err("Failed to read composite pixel: " +
               (res.error.empty() ? res.output : res.error));
  for (const auto& line : SplitLines(res.output)) {
    if (line.rfind("ERROR:", 0) == 0)
      return Err("Failed to read composite pixel: " + line.substr(6));
    if (line.rfind("PIXEL:", 0) == 0) {
      std::vector<int> parts;
      size_t pos = 6;
      while (pos <= line.size()) {
        size_t comma = line.find(',', pos);
        parts.push_back(std::stoi(line.substr(
            pos, comma == std::string::npos ? std::string::npos
                                            : comma - pos)));
        if (comma == std::string::npos)
          break;
        pos = comma + 1;
      }
      if (parts.size() == 4) {
        char hex[8];
        std::snprintf(hex, sizeof(hex), "#%02x%02x%02x", parts[0], parts[1],
                      parts[2]);
        return Ok(std::string(hex) + " (r=" + std::to_string(parts[0]) +
                   ", g=" + std::to_string(parts[1]) +
                   ", b=" + std::to_string(parts[2]) +
                   ", a=" + std::to_string(parts[3]) + ")");
      }
    }
  }
  return Err("No pixel data returned");
}

}  // namespace

void RegisterPixelTools(ToolRegistry* registry) {
  registry->Add(
      "draw_rows",
      "Draw pixels from rows of characters plus a colour legend "
      "(ASCII-art style; '.' leaves a pixel untouched).",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Target layer")},
                  {"frame_index", SchemaProp("integer", "1-based frame")},
                  {"x", SchemaProp("integer", "Left edge, sprite px")},
                  {"y", SchemaProp("integer", "Top edge, sprite px")},
                  {"rows", SchemaProp("array", "Equal-width strings, top-down")},
                  {"legend", SchemaProp("object", "char -> hex colour")},
                  {"outline", SchemaProp("string", "Optional 1px outline colour")},
                  {"create_if_missing", SchemaProp("boolean", "Create cel")}},
                 {"filename", "layer_name", "frame_index", "x", "y", "rows",
                  "legend"}),
      DrawRows);

  registry->Add(
      "read_rows",
      "Read a region as rows of characters plus a colour legend — the "
      "compact format draw_rows takes back.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"x", SchemaProp("integer", "Left of region")},
                  {"y", SchemaProp("integer", "Top of region")},
                  {"width", SchemaProp("integer", "Region width")},
                  {"height", SchemaProp("integer", "Region height")},
                  {"frame_index", SchemaProp("integer", "1-based frame")},
                  {"layer_name", SchemaProp("string", "Layer or '' for composite")}},
                 {"filename", "x", "y", "width", "height"}),
      ReadRows);

  registry->Add(
      "get_pixel_color",
      "Read the RGBA color of a single pixel on a layer/frame.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"x", SchemaProp("integer", "X coordinate")},
                  {"y", SchemaProp("integer", "Y coordinate")},
                  {"layer_name", SchemaProp("string", "Layer ('' = active)")},
                  {"frame_index", SchemaProp("integer", "1-based frame")}},
                 {"filename", "x", "y"}),
      GetPixelColor);

  registry->Add(
      "get_pixels_rect",
      "Read all pixel colors in a rectangle as a JSON array.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"x", SchemaProp("integer", "Left of region")},
                  {"y", SchemaProp("integer", "Top of region")},
                  {"width", SchemaProp("integer", "Region width")},
                  {"height", SchemaProp("integer", "Region height")},
                  {"layer_name", SchemaProp("string", "Layer ('' = active)")},
                  {"frame_index", SchemaProp("integer", "1-based frame")}},
                 {"filename", "x", "y", "width", "height"}),
      GetPixelsRect);

  registry->Add(
      "get_composite_pixel",
      "Read the RGBA colour visible at a pixel (all visible layers "
      "composited).",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"x", SchemaProp("integer", "X coordinate")},
                  {"y", SchemaProp("integer", "Y coordinate")},
                  {"frame_index", SchemaProp("integer", "1-based frame")}},
                 {"filename", "x", "y"}),
      GetCompositePixel);
}

}  // namespace aseprite_mcp

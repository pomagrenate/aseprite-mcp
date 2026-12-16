// Aseprite MCP server (C++)
// Copyright (C) 2026  Igara Studio S.A.
//
// This program is distributed under the terms of
// the End-User License Agreement for Aseprite.

#include <algorithm>
#include <array>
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
using PointSet = std::set<std::pair<int, int>>;

// ---- Shared Lua preambles -------------------------------------------------
// Two cel-resolution strategies, ported from the reference implementation:
//  * CelPreamble: target:cel() plus an inline newCel() fallback; used by
//    the *_at shape tools whose bodies work in cel-local coordinates.
//  * NormPreamble: normalize_cel() anchors a canvas-sized cel at (0,0) so
//    pset() can take sprite-global coordinates directly.

const char kSpriteHead[] =
    "local spr = app.activeSprite\n"
    "if not spr then print(\"ERROR:No active sprite\") return end\n"
    "\n";

const char kCelTail[] =
    "end)\n"
    "\n"
    "spr:saveAs(spr.filename)\n"
    "print(\"OK\")\n";

std::string CelPreamble(int frame_index,
                        const std::string& layer_name,
                        bool create_if_missing) {
  return std::string(kSpriteHead) +
         "local idx = " + std::to_string(frame_index) + "\n"
         "if idx < 1 or idx > #spr.frames then print(\"ERROR:Frame index out of range\") return end\n"
         "\n" +
         std::string(kFindLayerLua) +
         "local target = find_layer(spr, \"" + LuaEscape(layer_name) +
         "\")\n"
         "if not target then print(\"ERROR:Layer not found\") return end\n"
         "\n"
         "app.transaction(function()\n"
         "    app.activeLayer = target\n"
         "    app.activeFrame = spr.frames[idx]\n"
         "    local cel = target:cel(spr.frames[idx])\n"
         "    if not cel and " +
         (create_if_missing ? "true" : "false") +
         " then\n"
         "        local img = Image(spr.width, spr.height, spr.colorMode)\n"
         "        cel = spr:newCel(target, spr.frames[idx], img, Point(0, 0))\n"
         "    end\n"
         "    if not cel then return end\n";
}

// Head of the normalize_cel preamble: shared Lua snippets + sprite check.
std::string NormHead() {
  return std::string(kNormalizeCelLua) + kPSetLua + kFindLayerLua +
         kSpriteHead;
}

// Frame check + layer lookup + transaction open using normalize_cel.
std::string NormBody(int frame_index,
                     const std::string& layer_name,
                     bool create_if_missing) {
  return "local idx = " + std::to_string(frame_index) + "\n"
         "if idx < 1 or idx > #spr.frames then print(\"ERROR:Frame index out of range\") return end\n"
         "\n"
         "local target = find_layer(spr, \"" + LuaEscape(layer_name) +
         "\")\n"
         "if not target then print(\"ERROR:Layer not found\") return end\n"
         "\n"
         "app.transaction(function()\n"
         "    app.activeLayer = target\n"
         "    app.activeFrame = spr.frames[idx]\n"
         "    local cel = normalize_cel(spr, target, spr.frames[idx], " +
         (create_if_missing ? "true" : "false") + ")\n"
         "    if not cel then return end\n";
}

const char* kNormTail = kCelTail;

// ---- Argument helpers -----------------------------------------------------

// Reads the "pixels" array: [{"x": int, "y": int, "color": "#RRGGBB"}].
// Missing fields default like the Python dict.get() calls; an invalid
// colour aborts with an error result.
bool ReadPixelsArg(const json11::Json& args,
                   std::vector<std::pair<int, int>>* points,
                   std::vector<Rgba>* colors,
                   std::string* error) {
  points->clear();
  colors->clear();
  if (!args.is_object())
    return true;
  auto it = args.object_items().find("pixels");
  if (it == args.object_items().end() ||
      it->second.type() != json11::Json::ARRAY)
    return true;
  for (const auto& item : it->second.array_items()) {
    int x = 0, y = 0;
    std::string color = "#000000";
    if (item.is_object()) {
      auto xi = item.object_items().find("x");
      if (xi != item.object_items().end() && xi->second.is_number())
        x = xi->second.int_value();
      auto yi = item.object_items().find("y");
      if (yi != item.object_items().end() && yi->second.is_number())
        y = yi->second.int_value();
      auto ci = item.object_items().find("color");
      if (ci != item.object_items().end() &&
          ci->second.type() == json11::Json::STRING)
        color = ci->second.string_value();
    }
    Rgba rgba{};
    if (!ParseHexColor(color, &rgba[0], &rgba[1], &rgba[2], &rgba[3])) {
      *error = "Invalid color value: " + color;
      return false;
    }
    points->push_back({x, y});
    colors->push_back(rgba);
  }
  return true;
}

// Reads a [{"x": int, "y": int}] array (polygon/path points).
bool ReadPointsArg(const json11::Json& args,
                   std::vector<std::pair<int, int>>* points,
                   std::string* error) {
  points->clear();
  if (!args.is_object())
    return true;
  auto it = args.object_items().find("points");
  if (it == args.object_items().end() ||
      it->second.type() != json11::Json::ARRAY)
    return true;
  for (const auto& item : it->second.array_items()) {
    int x = 0, y = 0;
    if (item.is_object()) {
      auto xi = item.object_items().find("x");
      if (xi != item.object_items().end() && xi->second.is_number())
        x = xi->second.int_value();
      auto yi = item.object_items().find("y");
      if (yi != item.object_items().end() && yi->second.is_number())
        y = yi->second.int_value();
    }
    points->push_back({x, y});
    (void)error;
  }
  return true;
}

// Runs a generated script and maps the outcome to the Python-style
// "<ok>" / "Failed to <what>: <output>" message pair.
ToolResult RunDrawScript(const std::string& script,
                         const std::string& filename,
                         const std::string& ok_message,
                         const std::string& fail_prefix) {
  ProcessResult r =
      AsepriteProcess::RunLuaScriptChecked(script, filename, 0);
  if (!r.success)
    return Err(fail_prefix +
               (r.error.empty() ? r.output : r.error));
  return Ok(ok_message);
}

// ---- Pixel-map helpers (draw_iso_box) -------------------------------------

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

// Port of the reference _paint_pixels: puts sprite-global pixels
// {(x, y): rgba} on a layer/frame in one aseprite run via a palette +
// horizontal runs Lua table (same script shape as tools_pixels.cc).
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

// Pixels of a 2:1 isometric box: (top, left, right) sets of (x, y).
// Port of the reference _iso_box_faces.
struct IsoFaces {
  PointSet top;
  PointSet left;
  PointSet right;
};

IsoFaces IsoBoxFaces(int x, int y, int z, int w, int d, int h) {
  int tx = x, ty = y - z - h;  // top vertex of the top face
  IsoFaces faces;
  for (int k = 0; k <= w + d; ++k) {
    int left = k <= d ? tx - 2 * k : tx - 2 * d + 2 * (k - d);
    int right = k <= w ? tx + 1 + 2 * k : tx + 1 + 2 * w - 2 * (k - w);
    for (int px = left; px <= right; ++px)
      faces.top.insert({px, ty + k});
  }
  int split = tx + 2 * w - 2 * d;  // left column of the bottom vertex
  for (int c = tx - 2 * d; c <= split; ++c) {
    int below = ty + d + (c - (tx - 2 * d)) / 2;
    for (int i = 1; i <= h; ++i)
      faces.left.insert({c, below + i});
  }
  for (int c = split + 1; c <= tx + 2 * w + 1; ++c) {
    int below = ty + w + d - (c - split) / 2;
    for (int i = 1; i <= h; ++i)
      faces.right.insert({c, below + i});
  }
  return faces;
}

// ---- Tool handlers --------------------------------------------------------

ToolResult DrawPixelsAt(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index", 1);
  bool create_if_missing = ArgBool(args, "create_if_missing", true);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  std::vector<std::pair<int, int>> points;
  std::vector<Rgba> colors;
  std::string error;
  if (!ReadPixelsArg(args, &points, &colors, &error))
    return Err(error);

  std::string body =
      "        local img = cel.image\n"
      "        local cox = cel.position.x\n"
      "        local coy = cel.position.y\n";
  for (size_t i = 0; i < points.size(); ++i) {
    const Rgba& c = colors[i];
    body += "        img:putPixel(" + std::to_string(points[i].first) +
            " - cox, " + std::to_string(points[i].second) +
            " - coy, Color(" + std::to_string(c[0]) + ", " +
            std::to_string(c[1]) + ", " + std::to_string(c[2]) + ", " +
            std::to_string(c[3]) + "))\n";
  }

  std::string script = CelPreamble(frame_index, layer_name,
                                   create_if_missing) +
                       body + kCelTail;

  return RunDrawScript(
      script, filename,
      "Pixels drawn on '" + layer_name + "' frame " +
          std::to_string(frame_index) + " in " + filename,
      "Failed to draw pixels: ");
}

// Bresenham helpers shared by draw_line_at (cel-local coords).
const char kLineHelpers[] = R"LUA(
local function put_thick(img, x, y, color, size)
    local r = math.max(0, math.floor(size / 2))
    for oy = -r, r do
        for ox = -r, r do
            img:putPixel(x + ox, y + oy, color)
        end
    end
end

local function draw_line(img, x0, y0, x1, y1, color, size)
    local dx = math.abs(x1 - x0)
    local sx = x0 < x1 and 1 or -1
    local dy = -math.abs(y1 - y0)
    local sy = y0 < y1 and 1 or -1
    local err = dx + dy
    while true do
        if size > 1 then
            put_thick(img, x0, y0, color, size)
        else
            img:putPixel(x0, y0, color)
        end
        if x0 == x1 and y0 == y1 then break end
        local e2 = 2 * err
        if e2 >= dy then err = err + dy; x0 = x0 + sx end
        if e2 <= dx then err = err + dx; y0 = y0 + sy end
    end
end

)LUA";

ToolResult DrawLineAt(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index", 1);
  int x1 = ArgInt(args, "x1");
  int y1 = ArgInt(args, "y1");
  int x2 = ArgInt(args, "x2");
  int y2 = ArgInt(args, "y2");
  std::string color = ArgString(args, "color", "#000000");
  int thickness = ArgInt(args, "thickness", 1);
  bool create_if_missing = ArgBool(args, "create_if_missing", true);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  Rgba rgba{};
  if (!ParseHexColor(color, &rgba[0], &rgba[1], &rgba[2], &rgba[3]))
    return Err("Invalid color value: " + color);

  std::string script = std::string(kLineHelpers) +
                       CelPreamble(frame_index, layer_name,
                                   create_if_missing) +
                       "        local img = cel.image\n"
                       "        local cox = cel.position.x\n"
                       "        local coy = cel.position.y\n"
                       "        local color = Color(" +
                       std::to_string(rgba[0]) + ", " +
                       std::to_string(rgba[1]) + ", " +
                       std::to_string(rgba[2]) + ", " +
                       std::to_string(rgba[3]) + ")\n"
                       "        draw_line(img, " + std::to_string(x1) +
                       " - cox, " + std::to_string(y1) +
                       " - coy, " + std::to_string(x2) + " - cox, " +
                       std::to_string(y2) +
                       " - coy, color, " + std::to_string(thickness) +
                       ")\n" +
                       kCelTail;

  return RunDrawScript(
      script, filename,
      "Line drawn on '" + layer_name + "' frame " +
          std::to_string(frame_index) + " in " + filename,
      "Failed to draw line: ");
}

// app.useTool body used by the rectangle/circle/fill/ellipse _at tools.
std::string UseToolBody(const std::string& tool,
                        const Rgba& rgba,
                        const std::string& points_lua) {
  return "        local color = Color(" + std::to_string(rgba[0]) + ", " +
         std::to_string(rgba[1]) + ", " + std::to_string(rgba[2]) + ", " +
         std::to_string(rgba[3]) + ")\n"
         "        local tool = \"" + tool + "\"\n"
         "        app.useTool({\n"
         "            tool=tool,\n"
         "            color=color,\n"
         "            points={" + points_lua + "}\n"
         "        })\n";
}

ToolResult DrawRectangleAt(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index", 1);
  int x = ArgInt(args, "x");
  int y = ArgInt(args, "y");
  int width = ArgInt(args, "width");
  int height = ArgInt(args, "height");
  std::string color = ArgString(args, "color", "#000000");
  bool fill = ArgBool(args, "fill", false);
  bool create_if_missing = ArgBool(args, "create_if_missing", true);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (width <= 0 || height <= 0)
    return Err("Width and height must be > 0");

  Rgba rgba{};
  if (!ParseHexColor(color, &rgba[0], &rgba[1], &rgba[2], &rgba[3]))
    return Err("Invalid color value: " + color);

  int x2 = x + width - 1;
  int y2 = y + height - 1;
  std::string points = "Point(" + std::to_string(x) + ", " +
                       std::to_string(y) + "), Point(" +
                       std::to_string(x2) + ", " + std::to_string(y2) +
                       ")";

  std::string script = CelPreamble(frame_index, layer_name,
                                   create_if_missing) +
                       UseToolBody(fill ? "filled_rectangle" : "rectangle",
                                   rgba, points) +
                       kCelTail;

  return RunDrawScript(
      script, filename,
      "Rectangle drawn on '" + layer_name + "' frame " +
          std::to_string(frame_index) + " in " + filename,
      "Failed to draw rectangle: ");
}

ToolResult DrawCircleAt(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index", 1);
  int center_x = ArgInt(args, "center_x");
  int center_y = ArgInt(args, "center_y");
  int radius = ArgInt(args, "radius");
  std::string color = ArgString(args, "color", "#000000");
  bool fill = ArgBool(args, "fill", false);
  bool create_if_missing = ArgBool(args, "create_if_missing", true);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  Rgba rgba{};
  if (!ParseHexColor(color, &rgba[0], &rgba[1], &rgba[2], &rgba[3]))
    return Err("Invalid color value: " + color);

  std::string points =
      "Point(" + std::to_string(center_x - radius) + ", " +
      std::to_string(center_y - radius) + "), Point(" +
      std::to_string(center_x + radius) + ", " +
      std::to_string(center_y + radius) + ")";

  std::string script = CelPreamble(frame_index, layer_name,
                                   create_if_missing) +
                       UseToolBody(fill ? "filled_ellipse" : "ellipse",
                                   rgba, points) +
                       kCelTail;

  return RunDrawScript(
      script, filename,
      "Circle drawn on '" + layer_name + "' frame " +
          std::to_string(frame_index) + " in " + filename,
      "Failed to draw circle: ");
}

ToolResult FillAreaAt(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index", 1);
  int x = ArgInt(args, "x");
  int y = ArgInt(args, "y");
  std::string color = ArgString(args, "color", "#000000");
  bool create_if_missing = ArgBool(args, "create_if_missing", true);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  Rgba rgba{};
  if (!ParseHexColor(color, &rgba[0], &rgba[1], &rgba[2], &rgba[3]))
    return Err("Invalid color value: " + color);

  std::string points = "Point(" + std::to_string(x) + ", " +
                       std::to_string(y) + ")";

  std::string script = CelPreamble(frame_index, layer_name,
                                   create_if_missing) +
                       UseToolBody("paint_bucket", rgba, points) +
                       kCelTail;

  return RunDrawScript(
      script, filename,
      "Area filled on '" + layer_name + "' frame " +
          std::to_string(frame_index) + " in " + filename,
      "Failed to fill area: ");
}

// Lua helpers for the polygon fill (scanline even-odd rule).
const char kPolygonHelpers[] = R"LUA(
    -- Points are sprite-global; normalize_cel anchors the cel at (0,0)
    -- canvas-sized, so no cel-offset math is needed and pset() bounds-guards.
    local function draw_line(img, x0, y0, x1, y1, color)
        local dx = math.abs(x1 - x0)
        local sx = x0 < x1 and 1 or -1
        local dy = -math.abs(y1 - y0)
        local sy = y0 < y1 and 1 or -1
        local err = dx + dy
        while true do
            pset(img, x0, y0, color)
            if x0 == x1 and y0 == y1 then break end
            local e2 = 2 * err
            if e2 >= dy then err = err + dy; x0 = x0 + sx end
            if e2 <= dx then err = err + dx; y0 = y0 + sy end
        end
    end

    local function fill_polygon(img, pts, color)
        local minY = pts[1].y
        local maxY = pts[1].y
        for i = 2, #pts do
            if pts[i].y < minY then minY = pts[i].y end
            if pts[i].y > maxY then maxY = pts[i].y end
        end
        for y = minY, maxY do
            local nodes = {}
            local j = #pts
            for i = 1, #pts do
                local xi, yi = pts[i].x, pts[i].y
                local xj, yj = pts[j].x, pts[j].y
                if (yi < y and yj >= y) or (yj < y and yi >= y) then
                    local x = xi + (y - yi) * (xj - xi) / (yj - yi)
                    table.insert(nodes, x)
                end
                j = i
            end
            table.sort(nodes)
            for k = 1, #nodes, 2 do
                if nodes[k + 1] ~= nil then
                    local x_start = math.floor(nodes[k] + 0.5)
                    local x_end = math.floor(nodes[k + 1] + 0.5)
                    for x = x_start, x_end do
                        pset(img, x, y, color)
                    end
                end
            end
        end
    end

)LUA";

// Serializes [{x,y}, ...] as a Lua table body: {x=1, y=2}, {x=3, y=4}.
std::string PointsLua(const std::vector<std::pair<int, int>>& points) {
  std::string out;
  for (size_t i = 0; i < points.size(); ++i) {
    if (i)
      out += ", ";
    out += "{x=" + std::to_string(points[i].first) + ", y=" +
           std::to_string(points[i].second) + "}";
  }
  return out;
}

ToolResult DrawPolygon(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index", 1);
  bool fill = ArgBool(args, "fill", false);
  bool create_if_missing = ArgBool(args, "create_if_missing", true);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  std::vector<std::pair<int, int>> points;
  std::string error;
  if (!ReadPointsArg(args, &points, &error))
    return Err(error);
  if (points.size() < 3)
    return Err("Polygon requires at least 3 points");

  std::string color = ArgString(args, "color", "#000000");
  Rgba rgba{};
  if (!ParseHexColor(color, &rgba[0], &rgba[1], &rgba[2], &rgba[3]))
    return Err("Invalid color value: " + color);

  std::string script = NormHead() + kPolygonHelpers +
                       NormBody(frame_index, layer_name, create_if_missing) +
                       "        local img = cel.image\n"
                       "        local color = Color(" +
                       std::to_string(rgba[0]) + ", " +
                       std::to_string(rgba[1]) + ", " +
                       std::to_string(rgba[2]) + ", " +
                       std::to_string(rgba[3]) + ")\n"
                       "        local pts = { " + PointsLua(points) + " }\n"
                       "        if " + (fill ? "true" : "false") +
                       " then\n"
                       "            fill_polygon(img, pts, color)\n"
                       "        end\n"
                       "        for i = 1, #pts do\n"
                       "            local n = i + 1\n"
                       "            if n > #pts then n = 1 end\n"
                       "            draw_line(img, pts[i].x, pts[i].y, pts[n].x, pts[n].y, color)\n"
                       "        end\n" +
                       kNormTail;

  return RunDrawScript(
      script, filename,
      "Polygon drawn on '" + layer_name + "' frame " +
          std::to_string(frame_index) + " in " + filename,
      "Failed to draw polygon: ");
}

// Lua helpers for draw_path (thick Bresenham over sprite-global coords).
const char kPathHelpers[] = R"LUA(
    local function put_thick(img, x, y, color, size)
        local rad = math.max(0, math.floor(size / 2))
        for oy = -rad, rad do
            for ox = -rad, rad do
                pset(img, x + ox, y + oy, color)
            end
        end
    end

    local function draw_line(img, x0, y0, x1, y1, color, size)
        local dx = math.abs(x1 - x0)
        local sx = x0 < x1 and 1 or -1
        local dy = -math.abs(y1 - y0)
        local sy = y0 < y1 and 1 or -1
        local err = dx + dy
        while true do
            if size > 1 then
                put_thick(img, x0, y0, color, size)
            else
                pset(img, x0, y0, color)
            end
            if x0 == x1 and y0 == y1 then break end
            local e2 = 2 * err
            if e2 >= dy then err = err + dy; x0 = x0 + sx end
            if e2 <= dx then err = err + dx; y0 = y0 + sy end
        end
    end

)LUA";

ToolResult DrawPath(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index", 1);
  int thickness = ArgInt(args, "thickness", 1);
  bool create_if_missing = ArgBool(args, "create_if_missing", true);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  std::vector<std::pair<int, int>> points;
  std::string error;
  if (!ReadPointsArg(args, &points, &error))
    return Err(error);
  if (points.size() < 2)
    return Err("Path requires at least 2 points");

  std::string color = ArgString(args, "color", "#000000");
  Rgba rgba{};
  if (!ParseHexColor(color, &rgba[0], &rgba[1], &rgba[2], &rgba[3]))
    return Err("Invalid color value: " + color);

  std::string script = NormHead() + kPathHelpers +
                       NormBody(frame_index, layer_name, create_if_missing) +
                       "        local img = cel.image\n"
                       "        local color = Color(" +
                       std::to_string(rgba[0]) + ", " +
                       std::to_string(rgba[1]) + ", " +
                       std::to_string(rgba[2]) + ", " +
                       std::to_string(rgba[3]) + ")\n"
                       "        local pts = { " + PointsLua(points) + " }\n"
                       "        for i = 1, #pts - 1 do\n"
                       "            draw_line(img, pts[i].x, pts[i].y, pts[i + 1].x, pts[i + 1].y, color, " +
                       std::to_string(thickness) + ")\n"
                       "        end\n" +
                       kNormTail;

  return RunDrawScript(
      script, filename,
      "Path drawn on '" + layer_name + "' frame " +
          std::to_string(frame_index) + " in " + filename,
      "Failed to draw path: ");
}

ToolResult ApplyGradientRect(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index", 1);
  int x = ArgInt(args, "x");
  int y = ArgInt(args, "y");
  int width = ArgInt(args, "width");
  int height = ArgInt(args, "height");
  std::string color_start = ArgString(args, "color_start");
  std::string color_end = ArgString(args, "color_end");
  bool horizontal = ArgBool(args, "horizontal", true);
  bool create_if_missing = ArgBool(args, "create_if_missing", true);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (width <= 0 || height <= 0)
    return Err("Width and height must be > 0");

  Rgba sr{};
  if (!ParseHexColor(color_start, &sr[0], &sr[1], &sr[2], &sr[3]))
    return Err("Invalid color_start value: " + color_start);
  Rgba er{};
  if (!ParseHexColor(color_end, &er[0], &er[1], &er[2], &er[3]))
    return Err("Invalid color_end value: " + color_end);

  std::string script = NormHead() +
                       NormBody(frame_index, layer_name, create_if_missing) +
                       "        local img = cel.image\n"
                       "        local w = " + std::to_string(width) + "\n"
                       "        local h = " + std::to_string(height) + "\n"
                       "        for iy = 0, h - 1 do\n"
                       "            for ix = 0, w - 1 do\n"
                       "                local t = 0\n"
                       "                if " + (horizontal ? "true" : "false") +
                       " then\n"
                       "                    t = (w > 1) and (ix / (w - 1)) or 0\n"
                       "                else\n"
                       "                    t = (h > 1) and (iy / (h - 1)) or 0\n"
                       "                end\n"
                       "                local r = math.floor(" +
                       std::to_string(sr[0]) + " + (" +
                       std::to_string(er[0]) + " - " +
                       std::to_string(sr[0]) + ") * t + 0.5)\n"
                       "                local g = math.floor(" +
                       std::to_string(sr[1]) + " + (" +
                       std::to_string(er[1]) + " - " +
                       std::to_string(sr[1]) + ") * t + 0.5)\n"
                       "                local b = math.floor(" +
                       std::to_string(sr[2]) + " + (" +
                       std::to_string(er[2]) + " - " +
                       std::to_string(sr[2]) + ") * t + 0.5)\n"
                       "                local a = math.floor(" +
                       std::to_string(sr[3]) + " + (" +
                       std::to_string(er[3]) + " - " +
                       std::to_string(sr[3]) + ") * t + 0.5)\n"
                       "                pset(img, " + std::to_string(x) +
                       " + ix, " + std::to_string(y) +
                       " + iy, Color(r, g, b, a))\n"
                       "            end\n"
                       "        end\n" +
                       kNormTail;

  return RunDrawScript(
      script, filename,
      "Gradient applied on '" + layer_name + "' frame " +
          std::to_string(frame_index) + " in " + filename,
      "Failed to apply gradient: ");
}

ToolResult DrawEllipseAt(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index", 1);
  int center_x = ArgInt(args, "center_x");
  int center_y = ArgInt(args, "center_y");
  int radius_x = ArgInt(args, "radius_x");
  int radius_y = ArgInt(args, "radius_y");
  std::string color = ArgString(args, "color", "#000000");
  bool fill = ArgBool(args, "fill", false);
  bool create_if_missing = ArgBool(args, "create_if_missing", true);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (radius_x <= 0 || radius_y <= 0)
    return Err("radius_x and radius_y must be > 0");

  Rgba rgba{};
  if (!ParseHexColor(color, &rgba[0], &rgba[1], &rgba[2], &rgba[3]))
    return Err("Invalid color value: " + color);

  std::string points =
      "Point(" + std::to_string(center_x - radius_x) + ", " +
      std::to_string(center_y - radius_y) + "), Point(" +
      std::to_string(center_x + radius_x) + ", " +
      std::to_string(center_y + radius_y) + ")";

  std::string script = CelPreamble(frame_index, layer_name,
                                   create_if_missing) +
                       UseToolBody(fill ? "filled_ellipse" : "ellipse",
                                   rgba, points) +
                       kCelTail;

  return RunDrawScript(
      script, filename,
      "Ellipse drawn on '" + layer_name + "' frame " +
          std::to_string(frame_index) + " in " + filename,
      "Failed to draw ellipse: ");
}

ToolResult DrawIsoBox(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index", 1);
  int x = ArgInt(args, "x");
  int y = ArgInt(args, "y");
  int z = ArgInt(args, "z");
  int w = ArgInt(args, "w");
  int d = ArgInt(args, "d");
  int h = ArgInt(args, "h");
  std::string top = ArgString(args, "top");
  std::string left = ArgString(args, "left");
  std::string right = ArgString(args, "right");
  std::string outline = ArgString(args, "outline");
  bool create_if_missing = ArgBool(args, "create_if_missing", true);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (w < 1 || d < 1 || h < 0)
    return Err("w and d must be >= 1 and h >= 0");

  Rgba top_rgba{}, left_rgba{}, right_rgba{}, outline_rgba{};
  if (!ParseHexColor(top, &top_rgba[0], &top_rgba[1], &top_rgba[2],
                     &top_rgba[3]))
    return Err("Invalid color value for top: " + top);
  if (!ParseHexColor(left, &left_rgba[0], &left_rgba[1],
                     &left_rgba[2], &left_rgba[3]))
    return Err("Invalid color value for left: " + left);
  if (!ParseHexColor(right, &right_rgba[0], &right_rgba[1],
                     &right_rgba[2], &right_rgba[3]))
    return Err("Invalid color value for right: " + right);
  bool has_outline = false;
  if (!outline.empty()) {
    if (!ParseHexColor(outline, &outline_rgba[0], &outline_rgba[1],
                       &outline_rgba[2], &outline_rgba[3]))
      return Err("Invalid color value for outline: " + outline);
    has_outline = true;
  }

  IsoFaces faces = IsoBoxFaces(x, y, z, w, d, h);
  // Later faces overwrite earlier ones, like the Python dict update order.
  PixelMap pixels;
  for (const auto& p : faces.top)
    pixels[p] = top_rgba;
  for (const auto& p : faces.left)
    pixels[p] = left_rgba;
  for (const auto& p : faces.right)
    pixels[p] = right_rgba;

  PixelMap all = pixels;
  if (has_outline) {
    PixelMap edge = OutlineOf(pixels, outline_rgba);
    for (const auto& kv : edge)
      all[kv.first] = kv.second;
  }

  ProcessResult r =
      PaintPixels(filename, layer_name, frame_index, all, create_if_missing);
  if (!r.success)
    return Err("Failed to draw isometric box: " +
               (r.error.empty() ? r.output : r.error));

  // Bounds over the coloured pixels only (Python excludes the outline).
  int min_x = pixels.begin()->first.first;
  int max_x = min_x, min_y = pixels.begin()->first.second,
      max_y = min_y;
  for (const auto& kv : pixels) {
    min_x = std::min(min_x, kv.first.first);
    max_x = std::max(max_x, kv.first.first);
    min_y = std::min(min_y, kv.first.second);
    max_y = std::max(max_y, kv.first.second);
  }

  return Ok("Isometric box drawn on '" + layer_name + "' frame " +
            std::to_string(frame_index) + " in " + filename +
            ": covers x " + std::to_string(min_x) + "-" +
            std::to_string(max_x) + ", y " + std::to_string(min_y) + "-" +
            std::to_string(max_y));
}

}  // namespace

void RegisterDrawExtraTools(ToolRegistry* registry) {
  registry->Add(
      "draw_pixels_at",
      "Draw a list of pixels on a specific layer/frame.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Target layer")},
                  {"frame_index", SchemaProp("integer", "1-based frame")},
                  {"pixels", SchemaProp("array", "[{x, y, color}]")},
                  {"create_if_missing",
                   SchemaProp("boolean", "Create cel if missing")}},
                 {"filename", "layer_name", "frame_index", "pixels"}),
      DrawPixelsAt);

  registry->Add(
      "draw_line_at",
      "Draw a Bresenham line on a specific layer/frame.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Target layer")},
                  {"frame_index", SchemaProp("integer", "1-based frame")},
                  {"x1", SchemaProp("integer", "Start x")},
                  {"y1", SchemaProp("integer", "Start y")},
                  {"x2", SchemaProp("integer", "End x")},
                  {"y2", SchemaProp("integer", "End y")},
                  {"color", SchemaProp("string", "Hex colour")},
                  {"thickness", SchemaProp("integer", "Line thickness")},
                  {"create_if_missing",
                   SchemaProp("boolean", "Create cel if missing")}},
                 {"filename", "layer_name", "frame_index", "x1", "y1", "x2",
                  "y2"}),
      DrawLineAt);

  registry->Add(
      "draw_rectangle_at",
      "Draw an outline or filled rectangle on a specific layer/frame.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Target layer")},
                  {"frame_index", SchemaProp("integer", "1-based frame")},
                  {"x", SchemaProp("integer", "Left edge")},
                  {"y", SchemaProp("integer", "Top edge")},
                  {"width", SchemaProp("integer", "Rectangle width")},
                  {"height", SchemaProp("integer", "Rectangle height")},
                  {"color", SchemaProp("string", "Hex colour")},
                  {"fill", SchemaProp("boolean", "Fill the rectangle")},
                  {"create_if_missing",
                   SchemaProp("boolean", "Create cel if missing")}},
                 {"filename", "layer_name", "frame_index", "x", "y", "width",
                  "height"}),
      DrawRectangleAt);

  registry->Add(
      "draw_circle_at",
      "Draw an outline or filled circle (ellipse tool) on a layer/frame.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Target layer")},
                  {"frame_index", SchemaProp("integer", "1-based frame")},
                  {"center_x", SchemaProp("integer", "Center x")},
                  {"center_y", SchemaProp("integer", "Center y")},
                  {"radius", SchemaProp("integer", "Radius in px")},
                  {"color", SchemaProp("string", "Hex colour")},
                  {"fill", SchemaProp("boolean", "Fill the circle")},
                  {"create_if_missing",
                   SchemaProp("boolean", "Create cel if missing")}},
                 {"filename", "layer_name", "frame_index", "center_x",
                  "center_y", "radius"}),
      DrawCircleAt);

  registry->Add(
      "fill_area_at",
      "Fill a contiguous area (paint bucket) on a layer/frame.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Target layer")},
                  {"frame_index", SchemaProp("integer", "1-based frame")},
                  {"x", SchemaProp("integer", "Seed x")},
                  {"y", SchemaProp("integer", "Seed y")},
                  {"color", SchemaProp("string", "Hex colour")},
                  {"create_if_missing",
                   SchemaProp("boolean", "Create cel if missing")}},
                 {"filename", "layer_name", "frame_index", "x", "y"}),
      FillAreaAt);

  registry->Add(
      "draw_polygon",
      "Draw an outline or filled polygon on a layer/frame.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Target layer")},
                  {"frame_index", SchemaProp("integer", "1-based frame")},
                  {"points", SchemaProp("array", "[{x, y}, ...] >= 3")},
                  {"color", SchemaProp("string", "Hex colour")},
                  {"fill", SchemaProp("boolean", "Fill the polygon")},
                  {"create_if_missing",
                   SchemaProp("boolean", "Create cel if missing")}},
                 {"filename", "layer_name", "frame_index", "points"}),
      DrawPolygon);

  registry->Add(
      "draw_path",
      "Draw a thick polyline path on a layer/frame.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Target layer")},
                  {"frame_index", SchemaProp("integer", "1-based frame")},
                  {"points", SchemaProp("array", "[{x, y}, ...] >= 2")},
                  {"color", SchemaProp("string", "Hex colour")},
                  {"thickness", SchemaProp("integer", "Line thickness")},
                  {"create_if_missing",
                   SchemaProp("boolean", "Create cel if missing")}},
                 {"filename", "layer_name", "frame_index", "points"}),
      DrawPath);

  registry->Add(
      "apply_gradient_rect",
      "Apply a linear gradient fill to a rectangle on a layer/frame.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Target layer")},
                  {"frame_index", SchemaProp("integer", "1-based frame")},
                  {"x", SchemaProp("integer", "Left edge")},
                  {"y", SchemaProp("integer", "Top edge")},
                  {"width", SchemaProp("integer", "Rectangle width")},
                  {"height", SchemaProp("integer", "Rectangle height")},
                  {"color_start", SchemaProp("string", "Start colour")},
                  {"color_end", SchemaProp("string", "End colour")},
                  {"horizontal",
                   SchemaProp("boolean", "Horizontal gradient")},
                  {"create_if_missing",
                   SchemaProp("boolean", "Create cel if missing")}},
                 {"filename", "layer_name", "frame_index", "x", "y", "width",
                  "height", "color_start", "color_end"}),
      ApplyGradientRect);

  registry->Add(
      "draw_ellipse_at",
      "Draw an outline or filled ellipse on a layer/frame.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Target layer")},
                  {"frame_index", SchemaProp("integer", "1-based frame")},
                  {"center_x", SchemaProp("integer", "Center x")},
                  {"center_y", SchemaProp("integer", "Center y")},
                  {"radius_x", SchemaProp("integer", "Horizontal radius")},
                  {"radius_y", SchemaProp("integer", "Vertical radius")},
                  {"color", SchemaProp("string", "Hex colour")},
                  {"fill", SchemaProp("boolean", "Fill the ellipse")},
                  {"create_if_missing",
                   SchemaProp("boolean", "Create cel if missing")}},
                 {"filename", "layer_name", "frame_index", "center_x",
                  "center_y", "radius_x", "radius_y"}),
      DrawEllipseAt);

  registry->Add(
      "draw_iso_box",
      "Draw a solid box in 2:1 isometric projection on a layer/frame.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Target layer")},
                  {"frame_index", SchemaProp("integer", "1-based frame")},
                  {"x", SchemaProp("integer", "Back corner x")},
                  {"y", SchemaProp("integer", "Back corner y")},
                  {"z", SchemaProp("integer", "Elevation in px")},
                  {"w", SchemaProp("integer", "Units right-down")},
                  {"d", SchemaProp("integer", "Units left-down")},
                  {"h", SchemaProp("integer", "Height in px")},
                  {"top", SchemaProp("string", "Top face colour")},
                  {"left", SchemaProp("string", "Left face colour")},
                  {"right", SchemaProp("string", "Right face colour")},
                  {"outline", SchemaProp("string", "Optional outline colour")},
                  {"create_if_missing",
                   SchemaProp("boolean", "Create cel if missing")}},
                 {"filename", "layer_name", "frame_index", "x", "y", "z", "w",
                  "d", "h", "top", "left", "right"}),
      DrawIsoBox);
}

}  // namespace aseprite_mcp

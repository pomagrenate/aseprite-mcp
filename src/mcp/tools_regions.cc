// Aseprite MCP server (C++)
// Copyright (C) 2026  Igara Studio S.A.
//
// This program is distributed under the terms of
// the End-User License Agreement for Aseprite.

#include <cstdio>
#include <string>
#include <vector>

#include "aseprite_process.h"
#include "json11.hpp"
#include "lua.h"
#include "src/mcp/tool_args.h"
#include "src/mcp/tool_registry.h"

namespace aseprite_mcp {
namespace {

// RGB <-> HSL conversion. h in [0,360), s and l in [0,1].
// Port of HSL in aseprite_mcp/core/lua.py (no shared C++ constant yet).
const char kHslLua[] = R"LUA(
local function rgb_to_hsl(r, g, b)
    r, g, b = r / 255, g / 255, b / 255
    local maxc = math.max(r, g, b)
    local minc = math.min(r, g, b)
    local l = (maxc + minc) / 2
    if maxc == minc then return 0, 0, l end
    local d = maxc - minc
    local s
    if l > 0.5 then s = d / (2 - maxc - minc) else s = d / (maxc + minc) end
    local h
    if maxc == r then
        h = (g - b) / d
        if g < b then h = h + 6 end
    elseif maxc == g then
        h = (b - r) / d + 2
    else
        h = (r - g) / d + 4
    end
    return h * 60, s, l
end

local function hsl_to_rgb(h, s, l)
    h = h % 360
    if s <= 0 then
        local v = math.floor(l * 255 + 0.5)
        return v, v, v
    end
    local c = (1 - math.abs(2 * l - 1)) * s
    local hp = h / 60
    local x = c * (1 - math.abs(hp % 2 - 1))
    local r1, g1, b1 = 0, 0, 0
    if hp < 1 then r1, g1, b1 = c, x, 0
    elseif hp < 2 then r1, g1, b1 = x, c, 0
    elseif hp < 3 then r1, g1, b1 = 0, c, x
    elseif hp < 4 then r1, g1, b1 = 0, x, c
    elseif hp < 5 then r1, g1, b1 = x, 0, c
    else r1, g1, b1 = c, 0, x end
    local m = l - c / 2
    return math.floor((r1 + m) * 255 + 0.5),
           math.floor((g1 + m) * 255 + 0.5),
           math.floor((b1 + m) * 255 + 0.5)
end
)LUA";

// Parses "#RRGGBB" into r,g,b (alpha dropped). Returns false on invalid.
bool ParseRgb(const std::string& value, int* r, int* g, int* b) {
  int a = 0;
  return ParseHexColor(value, r, g, b, &a);
}

// Parses an "x,y,w,h" region like the reference parse_region.
// Empty/whitespace returns false with no error; otherwise ok=true means
// the region was parsed, ok=false means the string is the error message.
struct Region {
  int x = 0;
  int y = 0;
  int w = 0;
  int h = 0;
};

bool ParseRegion(const std::string& value,
                 Region* region,
                 std::string* error) {
  if (value.empty())
    return true;
  // Trim whitespace.
  size_t first = value.find_first_not_of(" \t\r\n");
  if (first == std::string::npos)
    return true;
  size_t last = value.find_last_not_of(" \t\r\n");
  std::string v = value.substr(first, last - first + 1);

  std::vector<std::string> parts;
  size_t pos = 0;
  while (pos <= v.size()) {
    size_t comma = v.find(',', pos);
    parts.push_back(v.substr(pos, comma == std::string::npos
                                      ? std::string::npos : comma - pos));
    if (comma == std::string::npos)
      break;
    pos = comma + 1;
  }
  if (parts.size() != 4) {
    *error = "Invalid region '" + value +
             "': use \"x,y,w,h\" in sprite pixels, e.g. \"8,4,16,12\"";
    return false;
  }
  int vals[4];
  for (int i = 0; i < 4; ++i) {
    // int() in Python tolerates surrounding whitespace and a sign.
    std::string p = parts[i];
    size_t b = p.find_first_not_of(" \t\r\n");
    size_t e = p.find_last_not_of(" \t\r\n");
    p = (b == std::string::npos) ? "" : p.substr(b, e - b + 1);
    size_t start = (p.size() > 0 && (p[0] == '-' || p[0] == '+')) ? 1 : 0;
    if (p.size() == start ||
        p.find_first_not_of("0123456789", start) != std::string::npos) {
      *error = "Invalid region '" + value +
               "': use \"x,y,w,h\" in sprite pixels, e.g. \"8,4,16,12\"";
      return false;
    }
    vals[i] = std::stoi(p);
  }
  if (vals[2] <= 0 || vals[3] <= 0) {
    *error = "Invalid region '" + value +
             "': width and height must be > 0";
    return false;
  }
  region->x = vals[0];
  region->y = vals[1];
  region->w = vals[2];
  region->h = vals[3];
  return true;
}

std::string Num(double v) {
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%.17g", v);
  return buf;
}

ToolResult OutlineCel(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index");
  std::string color = ArgString(args, "color", "#000000");
  bool include_diagonals = ArgBool(args, "include_diagonals", false);
  std::string region_arg = ArgString(args, "region");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  int r = 0, g = 0, b = 0;
  if (!ParseRgb(color, &r, &g, &b))
    return Err("Invalid color value: " + color);
  Region region;
  std::string region_error;
  if (!ParseRegion(region_arg, &region, &region_error))
    return Err(region_error);

  std::string safe_layer = LuaEscape(layer_name);
  std::string script =
      std::string(kFindLayerLua) + "\n" + kNormalizeCelLua + R"LUA(
local spr = app.activeSprite
if not spr then print("ERROR:No active sprite") return end

local idx = )LUA" + std::to_string(frame_index) + R"LUA(
if idx < 1 or idx > #spr.frames then print("ERROR:Frame index out of range") return end

local target = find_layer(spr, ")LUA" + safe_layer + R"LUA(")
if not target then print("ERROR:Layer not found") return end

app.transaction(function()
    local cel = normalize_cel(spr, target, spr.frames[idx], false)
    if not cel then print("ERROR:No cel at that layer/frame") return end
    local img = cel.image
    local src = img:clone()
    local outline = app.pixelColor.rgba()LUA" +
      std::to_string(r) + ", " + std::to_string(g) + ", " +
      std::to_string(b) + ", 255)\n"
      "\n"
      "        -- Shapes to outline: the whole cel, or only what lies in the region.\n"
      "        local x0, y0, x1, y1 = 0, 0, src.width - 1, src.height - 1\n"
      "        if " + std::to_string(region.w) + " > 0 then\n"
      "            x0, y0, x1, y1 = " + std::to_string(region.x) + ", " +
      std::to_string(region.y) + ", " + std::to_string(region.x) +
      " + " + std::to_string(region.w) + " - 1, " +
      std::to_string(region.y) + " + " + std::to_string(region.h) +
      " - 1\n"
      "        end\n"
      "\n"
      "        local function opaque(x, y)\n"
      "            if x < x0 or y < y0 or x > x1 or y > y1 then return false end\n"
      "            if x < 0 or y < 0 or x >= src.width or y >= src.height then return false end\n"
      "            return app.pixelColor.rgbaA(src:getPixel(x, y)) > 0\n"
      "        end\n"
      "\n"
      "        for py = math.max(0, y0 - 1), math.min(img.height - 1, y1 + 1) do\n"
      "            for px = math.max(0, x0 - 1), math.min(img.width - 1, x1 + 1) do\n"
      "                if app.pixelColor.rgbaA(src:getPixel(px, py)) == 0 then\n"
      "                    local touch = opaque(px - 1, py) or opaque(px + 1, py)\n"
      "                                  or opaque(px, py - 1) or opaque(px, py + 1)\n"
      "                    if not touch and " +
      std::string(include_diagonals ? "true" : "false") +
      " then\n"
      "                        touch = opaque(px - 1, py - 1) or opaque(px + 1, py - 1)\n"
      "                                or opaque(px - 1, py + 1) or opaque(px + 1, py + 1)\n"
      "                    end\n"
      "                    if touch then\n"
      "                        img:putPixel(px, py, outline)\n"
      "                    end\n"
      "                end\n"
      "            end\n"
      "        end\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Outline added to '" + layer_name + "' frame " +
                        std::to_string(frame_index) + " in " + filename);
}

ToolResult ReplaceColor(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index");
  std::string from_color = ArgString(args, "from_color");
  std::string to_color = ArgString(args, "to_color");
  int tolerance = ArgInt(args, "tolerance", 0);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  int sr = 0, sg = 0, sb = 0, dr = 0, dg = 0, db = 0;
  if (!ParseRgb(from_color, &sr, &sg, &sb) ||
      !ParseRgb(to_color, &dr, &dg, &db))
    return Err("Colors must use #RRGGBB values");
  if (tolerance < 0 || tolerance > 255)
    return Err("Tolerance must be between 0 and 255");

  std::string safe_layer = LuaEscape(layer_name);
  std::string script =
      std::string(kFindLayerLua) + R"LUA(
local spr = app.activeSprite
if not spr then print("ERROR:No active sprite") return end

local idx = )LUA" + std::to_string(frame_index) + R"LUA(
if idx < 1 or idx > #spr.frames then print("ERROR:Frame index out of range") return end

local target = find_layer(spr, ")LUA" + safe_layer + R"LUA(")
if not target then print("ERROR:Layer not found") return end

local cel = target:cel(spr.frames[idx])
if not cel then print("ERROR:No cel at that layer/frame") return end

local count = 0
app.transaction(function()
    local img = cel.image
    for py = 0, img.height - 1 do
        for px = 0, img.width - 1 do
            local v = img:getPixel(px, py)
            local a = app.pixelColor.rgbaA(v)
            if a > 0 then
                local cr = math.abs(app.pixelColor.rgbaR(v) - )LUA" +
      std::to_string(sr) + ")\n"
      "                local cg = math.abs(app.pixelColor.rgbaG(v) - " +
      std::to_string(sg) + ")\n"
      "                local cb = math.abs(app.pixelColor.rgbaB(v) - " +
      std::to_string(sb) + ")\n"
      "                if cr <= " + std::to_string(tolerance) +
      " and cg <= " + std::to_string(tolerance) +
      " and cb <= " + std::to_string(tolerance) + " then\n"
      "                    img:putPixel(px, py, app.pixelColor.rgba(" +
      std::to_string(dr) + ", " + std::to_string(dg) + ", " +
      std::to_string(db) + ", a))\n"
      "                    count = count + 1\n"
      "                end\n"
      "            end\n"
      "        end\n"
      "    end\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"COUNT:\" .. count)\n";

  ProcessResult r =
      AsepriteProcess::RunLuaScriptChecked(script, filename, 0);
  if (!r.success)
    return Err("Failed to replace color: " +
               (r.error.empty() ? r.output : r.error));

  std::string count = "?";
  for (const auto& line : SplitLines(r.output)) {
    if (line.rfind("COUNT:", 0) == 0)
      count = line.substr(6);
  }
  return Ok("Replaced " + count + " pixels " + from_color + " -> " +
            to_color + " on '" + layer_name + "' frame " +
            std::to_string(frame_index) + " in " + filename);
}

ToolResult AdjustHsl(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index");
  double hue_shift = ArgDouble(args, "hue_shift", 0);
  double saturation_shift = ArgDouble(args, "saturation_shift", 0);
  double lightness_shift = ArgDouble(args, "lightness_shift", 0);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (hue_shift < -360 || hue_shift > 360)
    return Err("hue_shift must be between -360 and 360");
  if (saturation_shift < -100 || saturation_shift > 100)
    return Err("saturation_shift must be between -100 and 100");
  if (lightness_shift < -100 || lightness_shift > 100)
    return Err("lightness_shift must be between -100 and 100");

  std::string safe_layer = LuaEscape(layer_name);
  std::string script =
      std::string(kFindLayerLua) + "\n" + kHslLua + R"LUA(
local spr = app.activeSprite
if not spr then print("ERROR:No active sprite") return end

local idx = )LUA" + std::to_string(frame_index) + R"LUA(
if idx < 1 or idx > #spr.frames then print("ERROR:Frame index out of range") return end

local target = find_layer(spr, ")LUA" + safe_layer + R"LUA(")
if not target then print("ERROR:Layer not found") return end

local cel = target:cel(spr.frames[idx])
if not cel then print("ERROR:No cel at that layer/frame") return end

app.transaction(function()
    local img = cel.image
    for py = 0, img.height - 1 do
        for px = 0, img.width - 1 do
            local v = img:getPixel(px, py)
            local a = app.pixelColor.rgbaA(v)
            if a > 0 then
                local h, s, l = rgb_to_hsl(
                    app.pixelColor.rgbaR(v),
                    app.pixelColor.rgbaG(v),
                    app.pixelColor.rgbaB(v))
                h = h + )LUA" + Num(hue_shift) + R"LUA(
                s = math.min(1, math.max(0, s + )LUA" +
      Num(saturation_shift) + R"LUA( / 100))
                l = math.min(1, math.max(0, l + )LUA" +
      Num(lightness_shift) + R"LUA( / 100))
                local nr, ng, nb = hsl_to_rgb(h, s, l)
                img:putPixel(px, py, app.pixelColor.rgba(nr, ng, nb, a))
            end
        end
    end
end)

spr:saveAs(spr.filename)
print("OK")
)LUA";

  char sign_buf[128];
  std::snprintf(sign_buf, sizeof(sign_buf), "%+g", hue_shift);
  std::string hsign(sign_buf);
  std::snprintf(sign_buf, sizeof(sign_buf), "%+g", saturation_shift);
  std::string ssign(sign_buf);
  std::snprintf(sign_buf, sizeof(sign_buf), "%+g", lightness_shift);
  std::string lsign(sign_buf);

  return RunChecked(script, filename,
                    "Adjusted HSL (h" + hsign + ", s" + ssign + ", l" +
                        lsign + ") on '" + layer_name + "' frame " +
                        std::to_string(frame_index) + " in " + filename);
}

// Shared bayer 4x4 matrix used by the two dither tools.
const char kBayerLua[] = R"LUA(
    local bayer = {
        { 0,  8,  2, 10},
        {12,  4, 14,  6},
        { 3, 11,  1,  9},
        {15,  7, 13,  5},
    }
)LUA";

ToolResult ApplyDitherGradient(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index");
  int x = ArgInt(args, "x");
  int y = ArgInt(args, "y");
  int width = ArgInt(args, "width");
  int height = ArgInt(args, "height");
  std::string color_start = ArgString(args, "color_start");
  std::string color_end = ArgString(args, "color_end");
  bool horizontal = ArgBool(args, "horizontal", false);
  bool create_if_missing = ArgBool(args, "create_if_missing", true);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (width <= 0 || height <= 0)
    return Err("Width and height must be > 0");

  int r1 = 0, g1 = 0, b1 = 0, r2 = 0, g2 = 0, b2 = 0;
  if (!ParseRgb(color_start, &r1, &g1, &b1) ||
      !ParseRgb(color_end, &r2, &g2, &b2))
    return Err("Colors must use #RRGGBB values");

  // axis expression and span mirror the Python implementation.
  std::string axis = horizontal ? "px - " + std::to_string(x)
                                : "py - " + std::to_string(y);
  int span = horizontal ? width : height;
  std::string create = create_if_missing ? "true" : "false";

  std::string safe_layer = LuaEscape(layer_name);
  std::string script =
      std::string(kFindLayerLua) + "\n" + kNormalizeCelLua + "\n" +
      kPSetLua + "\n" + kBayerLua + R"LUA(
local spr = app.activeSprite
if not spr then print("ERROR:No active sprite") return end

local idx = )LUA" + std::to_string(frame_index) + R"LUA(
if idx < 1 or idx > #spr.frames then print("ERROR:Frame index out of range") return end

local target = find_layer(spr, ")LUA" + safe_layer + R"LUA(")
if not target then print("ERROR:Layer not found") return end

app.transaction(function()
    local cel = normalize_cel(spr, target, spr.frames[idx], )LUA" +
      create + R"LUA(
    if not cel then print("ERROR:No cel at that layer/frame") return end
    local img = cel.image
    local c1 = app.pixelColor.rgba()LUA" +
      std::to_string(r1) + ", " + std::to_string(g1) + ", " +
      std::to_string(b1) + ", 255)\n"
      "    local c2 = app.pixelColor.rgba(" + std::to_string(r2) + ", " +
      std::to_string(g2) + ", " + std::to_string(b2) + ", 255)\n"
      "    for py = " + std::to_string(y) + ", " +
      std::to_string(y) + " + " + std::to_string(height) + " - 1 do\n"
      "        for px = " + std::to_string(x) + ", " +
      std::to_string(x) + " + " + std::to_string(width) + " - 1 do\n"
      "            local f = (" + axis + ") / math.max(1, " +
      std::to_string(span) + " - 1)\n"
      "            local threshold = (bayer[(py % 4) + 1][(px % 4) + 1] + 0.5) / 16\n"
      "            if f >= threshold then\n"
      "                pset(img, px, py, c2)\n"
      "            else\n"
      "                pset(img, px, py, c1)\n"
      "            end\n"
      "        end\n"
      "    end\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Dithered " +
                        std::string(horizontal ? "horizontal" : "vertical") +
                        " gradient " + color_start + " -> " + color_end +
                        " applied at (" + std::to_string(x) + "," +
                        std::to_string(y) + ") " + std::to_string(width) +
                        "x" + std::to_string(height) + " on '" + layer_name +
                        "' frame " + std::to_string(frame_index) + " in " +
                        filename);
}

ToolResult ApplyDitherPattern(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index");
  int x = ArgInt(args, "x");
  int y = ArgInt(args, "y");
  int width = ArgInt(args, "width");
  int height = ArgInt(args, "height");
  std::string color_a = ArgString(args, "color_a");
  std::string color_b = ArgString(args, "color_b");
  double density = ArgDouble(args, "density", 0.5);
  bool create_if_missing = ArgBool(args, "create_if_missing", true);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (width <= 0 || height <= 0)
    return Err("Width and height must be > 0");
  if (density < 0 || density > 1)
    return Err("density must be between 0.0 and 1.0");

  int r1 = 0, g1 = 0, b1 = 0, r2 = 0, g2 = 0, b2 = 0;
  if (!ParseRgb(color_a, &r1, &g1, &b1) ||
      !ParseRgb(color_b, &r2, &g2, &b2))
    return Err("Colors must use #RRGGBB values");
  std::string create = create_if_missing ? "true" : "false";

  std::string safe_layer = LuaEscape(layer_name);
  std::string script =
      std::string(kFindLayerLua) + "\n" + kNormalizeCelLua + "\n" +
      kPSetLua + "\n" + kBayerLua + R"LUA(
local spr = app.activeSprite
if not spr then print("ERROR:No active sprite") return end

local idx = )LUA" + std::to_string(frame_index) + R"LUA(
if idx < 1 or idx > #spr.frames then print("ERROR:Frame index out of range") return end

local target = find_layer(spr, ")LUA" + safe_layer + R"LUA(")
if not target then print("ERROR:Layer not found") return end

app.transaction(function()
    local cel = normalize_cel(spr, target, spr.frames[idx], )LUA" +
      create + R"LUA(
    if not cel then print("ERROR:No cel at that layer/frame") return end
    local img = cel.image
    local ca = app.pixelColor.rgba()LUA" +
      std::to_string(r1) + ", " + std::to_string(g1) + ", " +
      std::to_string(b1) + ", 255)\n"
      "    local cb = app.pixelColor.rgba(" + std::to_string(r2) + ", " +
      std::to_string(g2) + ", " + std::to_string(b2) + ", 255)\n"
      "    for py = " + std::to_string(y) + ", " +
      std::to_string(y) + " + " + std::to_string(height) + " - 1 do\n"
      "        for px = " + std::to_string(x) + ", " +
      std::to_string(x) + " + " + std::to_string(width) + " - 1 do\n"
      "            local threshold = (bayer[(py % 4) + 1][(px % 4) + 1] + 0.5) / 16\n"
      "            if " + Num(density) + " > threshold then\n"
      "                pset(img, px, py, cb)\n"
      "            else\n"
      "                pset(img, px, py, ca)\n"
      "            end\n"
      "        end\n"
      "    end\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Dither pattern (" + color_a + "/" + color_b +
                        ", density " + Num(density) + ") applied at (" +
                        std::to_string(x) + "," + std::to_string(y) + ") " +
                        std::to_string(width) + "x" +
                        std::to_string(height) + " on '" + layer_name +
                        "' frame " + std::to_string(frame_index) + " in " +
                        filename);
}

}  // namespace

void RegisterRegionTools(ToolRegistry* registry) {
  registry->Add(
      "outline_cel",
      "Add a 1px outline around all opaque pixels of a cel. Transparent "
      "pixels adjacent to opaque pixels are filled with the outline "
      "color; option region limits the shapes outlined to \"x,y,w,h\".",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Layer to outline")},
                  {"frame_index",
                   SchemaProp("integer", "Frame index starting at 1")},
                  {"color",
                   SchemaProp("string", "Outline hex color (default #000000)")},
                  {"include_diagonals",
                   SchemaProp("boolean",
                              "Also outline diagonal neighbors")},
                  {"region",
                   SchemaProp("string",
                              "Optional \"x,y,w,h\" region in sprite pixels")}},
                 {"filename", "layer_name", "frame_index"}),
      OutlineCel);

  registry->Add(
      "replace_color",
      "Replace one color with another in a cel, preserving alpha.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Layer to operate on")},
                  {"frame_index",
                   SchemaProp("integer", "Frame index starting at 1")},
                  {"from_color",
                   SchemaProp("string", "Hex color to replace, e.g. #FF0000")},
                  {"to_color",
                   SchemaProp("string", "Replacement hex color")},
                  {"tolerance",
                   SchemaProp("integer",
                              "Per-channel tolerance 0-255 (0 = exact)")}},
                 {"filename", "layer_name", "frame_index", "from_color",
                  "to_color"}),
      ReplaceColor);

  registry->Add(
      "adjust_hsl",
      "Shift hue, saturation, and lightness of all opaque pixels in a cel.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Layer to adjust")},
                  {"frame_index",
                   SchemaProp("integer", "Frame index starting at 1")},
                  {"hue_shift",
                   SchemaProp("number", "Degrees to rotate hue, -360..360")},
                  {"saturation_shift",
                   SchemaProp("number", "Saturation delta, -100..100")},
                  {"lightness_shift",
                   SchemaProp("number", "Lightness delta, -100..100")}},
                 {"filename", "layer_name", "frame_index"}),
      AdjustHsl);

  registry->Add(
      "apply_dither_gradient",
      "Fill a rectangle with a two-color gradient using Bayer 4x4 ordered "
      "dithering (pixel-art blending without intermediate colors).",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Layer to draw on")},
                  {"frame_index",
                   SchemaProp("integer", "Frame index starting at 1")},
                  {"x", SchemaProp("integer", "Left edge")},
                  {"y", SchemaProp("integer", "Top edge")},
                  {"width", SchemaProp("integer", "Rectangle width")},
                  {"height", SchemaProp("integer", "Rectangle height")},
                  {"color_start",
                   SchemaProp("string", "Hex color at start of gradient")},
                  {"color_end",
                   SchemaProp("string", "Hex color at end of gradient")},
                  {"horizontal",
                   SchemaProp("boolean",
                              "Left-to-right instead of top-to-bottom")},
                  {"create_if_missing",
                   SchemaProp("boolean", "Create the cel if missing")}},
                 {"filename", "layer_name", "frame_index", "x", "y", "width",
                  "height", "color_start", "color_end"}),
      ApplyDitherGradient);

  registry->Add(
      "apply_dither_pattern",
      "Fill a rectangle with a uniform Bayer-dithered mix of two colors; "
      "density is the fraction of color_b (0.0-1.0).",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Layer to draw on")},
                  {"frame_index",
                   SchemaProp("integer", "Frame index starting at 1")},
                  {"x", SchemaProp("integer", "Left edge")},
                  {"y", SchemaProp("integer", "Top edge")},
                  {"width", SchemaProp("integer", "Rectangle width")},
                  {"height", SchemaProp("integer", "Rectangle height")},
                  {"color_a", SchemaProp("string", "Base hex color")},
                  {"color_b", SchemaProp("string", "Mixed-in hex color")},
                  {"density",
                   SchemaProp("number", "Fraction of color_b, 0.0-1.0")},
                  {"create_if_missing",
                   SchemaProp("boolean", "Create the cel if missing")}},
                 {"filename", "layer_name", "frame_index", "x", "y", "width",
                  "height", "color_a", "color_b"}),
      ApplyDitherPattern);
}

}  // namespace aseprite_mcp

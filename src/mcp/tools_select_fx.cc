// Aseprite MCP server (C++)
// Copyright (C) 2026  Igara Studio S.A.
//
// This program is distributed under the terms of
// the End-User License Agreement for Aseprite.

#include <algorithm>
#include <string>
#include <vector>

#include "aseprite_process.h"
#include "json11.hpp"
#include "lua.h"
#include "src/mcp/tool_args.h"
#include "src/mcp/tool_registry.h"

namespace aseprite_mcp {
namespace {

// Parses "#RRGGBB" into r,g,b (alpha dropped). Returns false on invalid.
bool ParseRgb(const std::string& value, int* r, int* g, int* b) {
  int a = 0;
  return ParseHexColor(value, r, g, b, &a);
}

// Runs a Lua batch script through the checked protocol and maps the
// outcome to a ToolResult, preserving the Python "<prefix>: <output>"
// failure style.
ToolResult RunCheckedMsg(const std::string& script,
                         const std::string& filename,
                         const std::string& ok_message,
                         const std::string& fail_prefix) {
  ProcessResult r = AsepriteProcess::RunLuaScriptChecked(script, filename, 0);
  if (!r.success)
    return Err(fail_prefix + ": " +
               (r.timed_out ? r.error
                            : (r.error.empty() ? r.output : r.error)));
  return Ok(ok_message);
}

// ---------------------------------------------------------------------------
// selection.py ports
// ---------------------------------------------------------------------------

ToolResult MoveRegion(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index");
  int x = ArgInt(args, "x");
  int y = ArgInt(args, "y");
  int width = ArgInt(args, "width");
  int height = ArgInt(args, "height");
  int dest_x = ArgInt(args, "dest_x");
  int dest_y = ArgInt(args, "dest_y");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (width <= 0 || height <= 0)
    return Err("Width and height must be > 0");

  std::string safe_layer = LuaEscape(layer_name);
  std::string script =
      std::string(kFindLayerLua) + "\n" + kNormalizeCelLua + "\n" +
      kPSetLua + R"LUA(
local X, Y, W, H, DX, DY = )LUA" +
      std::to_string(x) + ", " + std::to_string(y) + ", " +
      std::to_string(width) + ", " + std::to_string(height) + ", " +
      std::to_string(dest_x) + ", " + std::to_string(dest_y) + R"LUA(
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

    local buf = {}
    for ry = 0, H - 1 do
        buf[ry] = {}
        for rx = 0, W - 1 do
            local sx = X + rx
            local sy = Y + ry
            if sx >= 0 and sy >= 0 and sx < img.width and sy < img.height then
                buf[ry][rx] = img:getPixel(sx, sy)
                img:putPixel(sx, sy, 0)
            else
                buf[ry][rx] = 0
            end
        end
    end

    for ry = 0, H - 1 do
        for rx = 0, W - 1 do
            local v = buf[ry][rx]
            if app.pixelColor.rgbaA(v) > 0 then
                pset(img, DX + rx, DY + ry, v)
            end
        end
    end
end)

spr:saveAs(spr.filename)
print("OK")
)LUA";

  return RunCheckedMsg(
      script, filename,
      "Moved " + std::to_string(width) + "x" + std::to_string(height) +
          " region from (" + std::to_string(x) + "," + std::to_string(y) +
          ") to (" + std::to_string(dest_x) + "," +
          std::to_string(dest_y) + ") on '" + layer_name + "' frame " +
          std::to_string(frame_index) + " in " + filename,
      "Failed to move region");
}

ToolResult CopyRegion(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index");
  int x = ArgInt(args, "x");
  int y = ArgInt(args, "y");
  int width = ArgInt(args, "width");
  int height = ArgInt(args, "height");
  int dest_x = ArgInt(args, "dest_x");
  int dest_y = ArgInt(args, "dest_y");
  std::string target_layer_name = ArgString(args, "target_layer_name");
  int target_frame_index = ArgInt(args, "target_frame_index", 0);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (width <= 0 || height <= 0)
    return Err("Width and height must be > 0");

  std::string target_layer =
      target_layer_name.empty() ? layer_name : target_layer_name;
  int target_frame =
      target_frame_index >= 1 ? target_frame_index : frame_index;

  std::string safe_layer = LuaEscape(layer_name);
  std::string safe_target_layer = LuaEscape(target_layer);
  std::string script =
      std::string(kFindLayerLua) + "\n" + kNormalizeCelLua + "\n" +
      kPSetLua + R"LUA(
local X, Y, W, H, DX, DY = )LUA" +
      std::to_string(x) + ", " + std::to_string(y) + ", " +
      std::to_string(width) + ", " + std::to_string(height) + ", " +
      std::to_string(dest_x) + ", " + std::to_string(dest_y) + R"LUA(
local src_idx, dst_idx = )LUA" +
      std::to_string(frame_index) + ", " + std::to_string(target_frame) +
      R"LUA(
local spr = app.activeSprite
if not spr then print("ERROR:No active sprite") return end

if src_idx < 1 or src_idx > #spr.frames then print("ERROR:Source frame index out of range") return end
if dst_idx < 1 or dst_idx > #spr.frames then print("ERROR:Target frame index out of range") return end

local src_layer = find_layer(spr, ")LUA" + safe_layer + R"LUA(")
if not src_layer then print("ERROR:Source layer not found") return end
local dst_layer = find_layer(spr, ")LUA" + safe_target_layer + R"LUA(")
if not dst_layer then print("ERROR:Target layer not found") return end

app.transaction(function()
    local src_cel = normalize_cel(spr, src_layer, spr.frames[src_idx], false)
    if not src_cel then print("ERROR:No cel at source layer/frame") return end
    local src_img = src_cel.image

    local buf = {}
    for ry = 0, H - 1 do
        buf[ry] = {}
        for rx = 0, W - 1 do
            local sx = X + rx
            local sy = Y + ry
            if sx >= 0 and sy >= 0 and sx < src_img.width and sy < src_img.height then
                buf[ry][rx] = src_img:getPixel(sx, sy)
            else
                buf[ry][rx] = 0
            end
        end
    end

    local dst_cel = normalize_cel(spr, dst_layer, spr.frames[dst_idx], true)
    local dst_img = dst_cel.image
    for ry = 0, H - 1 do
        for rx = 0, W - 1 do
            local v = buf[ry][rx]
            if app.pixelColor.rgbaA(v) > 0 then
                pset(dst_img, DX + rx, DY + ry, v)
            end
        end
    end
end)

spr:saveAs(spr.filename)
print("OK")
)LUA";

  return RunCheckedMsg(
      script, filename,
      "Copied " + std::to_string(width) + "x" + std::to_string(height) +
          " region from (" + std::to_string(x) + "," + std::to_string(y) +
          ") to (" + std::to_string(dest_x) + "," +
          std::to_string(dest_y) + ") in " + filename,
      "Failed to copy region");
}

ToolResult EraseRegion(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index");
  int x = ArgInt(args, "x");
  int y = ArgInt(args, "y");
  int width = ArgInt(args, "width");
  int height = ArgInt(args, "height");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (width <= 0 || height <= 0)
    return Err("Width and height must be > 0");

  std::string safe_layer = LuaEscape(layer_name);
  std::string script =
      std::string(kFindLayerLua) + "\n" + kNormalizeCelLua + R"LUA(
local X, Y, W, H = )LUA" +
      std::to_string(x) + ", " + std::to_string(y) + ", " +
      std::to_string(width) + ", " + std::to_string(height) + R"LUA(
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
    for py = math.max(0, Y), math.min(img.height - 1, Y + H - 1) do
        for px = math.max(0, X), math.min(img.width - 1, X + W - 1) do
            img:putPixel(px, py, 0)
        end
    end
end)

spr:saveAs(spr.filename)
print("OK")
)LUA";

  return RunCheckedMsg(
      script, filename,
      "Erased " + std::to_string(width) + "x" + std::to_string(height) +
          " region at (" + std::to_string(x) + "," + std::to_string(y) +
          ") on '" + layer_name + "' frame " + std::to_string(frame_index) +
          " in " + filename,
      "Failed to erase region");
}

ToolResult EraseColor(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index");
  std::string color = ArgString(args, "color");
  int tolerance = ArgInt(args, "tolerance", 0);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  int r = 0, g = 0, b = 0;
  if (!ParseRgb(color, &r, &g, &b))
    return Err("Invalid color value: " + color);
  if (tolerance < 0 || tolerance > 255)
    return Err("Tolerance must be between 0 and 255");

  std::string safe_layer = LuaEscape(layer_name);
  std::string script =
      std::string(kFindLayerLua) + R"LUA(
local TR, TG, TB, TOL = )LUA" +
      std::to_string(r) + ", " + std::to_string(g) + ", " +
      std::to_string(b) + ", " + std::to_string(tolerance) + R"LUA(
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
            if app.pixelColor.rgbaA(v) > 0 then
                local dr = math.abs(app.pixelColor.rgbaR(v) - TR)
                local dg = math.abs(app.pixelColor.rgbaG(v) - TG)
                local db = math.abs(app.pixelColor.rgbaB(v) - TB)
                if dr <= TOL and dg <= TOL and db <= TOL then
                    img:putPixel(px, py, 0)
                    count = count + 1
                end
            end
        end
    end
end)

spr:saveAs(spr.filename)
print("COUNT:" .. count)
)LUA";

  ProcessResult pr =
      AsepriteProcess::RunLuaScriptChecked(script, filename, 0);
  if (!pr.success)
    return Err("Failed to erase color: " +
               (pr.timed_out ? pr.error
                             : (pr.error.empty() ? pr.output : pr.error)));

  std::string count = "?";
  for (const auto& line : SplitLines(pr.output)) {
    if (line.rfind("COUNT:", 0) == 0)
      count = line.substr(6);
  }
  return Ok("Erased " + count + " pixels of " + color + " on '" +
            layer_name + "' frame " + std::to_string(frame_index) +
            " in " + filename);
}

// ---------------------------------------------------------------------------
// native_fx.py ports
// ---------------------------------------------------------------------------

// Built-in convolution-matrix resource names (Aseprite data/convmatr.def).
const char* const kConvolutionMatrices[] = {
    "brightness", "contrast", "negative",
    "blur-3x3", "blur-3x3-hard", "blur-5x5", "blur-7x7", "blur-9x9",
    "blur-17x17", "blur-5x3-left", "blur-17x3-left", "blur-3x17-top",
    "blur-5x5-diagonal(\\)", "blur-5x5-diagonal(/)",
    "sharpen-3x3", "sharpen-5x5", "sharpen-7x7",
    "edges-find", "edges-find-horizontal", "edges-find-vertical",
    "misc-contour", "misc-texturize", "misc-emboss", "misc-marmolize",
    "misc-rock", "misc-rock-edges",
    "drunk-3x3_x", "drunk-3x3_+", "drunk-5x5_x", "drunk-5x5_+",
    "drunk-7x7_x", "drunk-7x7_+", "drunk-9x9_x", "drunk-9x9_+",
    "drunk-17x17_x", "drunk-17x17_+", "drunk-17x17_o",
    "outline-transparent-layer-(cross)", "outline-transparent-layer-(square)",
};

const size_t kConvolutionMatrixCount =
    sizeof(kConvolutionMatrices) / sizeof(kConvolutionMatrices[0]);

bool IsConvolutionMatrix(const std::string& name) {
  for (size_t i = 0; i < kConvolutionMatrixCount; ++i) {
    if (name == kConvolutionMatrices[i])
      return true;
  }
  return false;
}

// Port of core/native.py build_native_command_script: activates the
// target frame/layer, optionally scopes via a selection, wraps the
// command in a transaction, saves, and speaks the ERROR:/OK protocol.
std::string BuildNativeCommandScript(const std::string& command_lua,
                                     const std::string& layer_name,
                                     int frame_index,
                                     bool has_region,
                                     int rx,
                                     int ry,
                                     int rw,
                                     int rh) {
  std::string safe_layer = LuaEscape(layer_name);
  std::string sel_set;
  std::string sel_clear;
  if (has_region) {
    sel_set = "spr.selection = Selection(Rectangle(" + std::to_string(rx) +
              ", " + std::to_string(ry) + ", " + std::to_string(rw) +
              ", " + std::to_string(rh) + "))\n";
    sel_clear = "spr.selection:deselect()\n";
  }
  return std::string(kFindLayerLua) + "\n" +
         "local spr = app.activeSprite\n"
         "if not spr then print(\"ERROR:No active sprite\") return end\n"
         "local idx = " +
         std::to_string(frame_index) + "\n"
         "if idx < 1 or idx > #spr.frames then print(\"ERROR:Frame index out of range\") return end\n"
         "app.activeFrame = spr.frames[idx]\n"
         "if \"" +
         safe_layer + "\" ~= \"\" then\n"
         "    local target = find_layer(spr, \"" +
         safe_layer + "\")\n"
         "    if not target then print(\"ERROR:Layer not found\") return end\n"
         "    app.activeLayer = target\n"
         "end\n" +
         sel_set +
         "app.transaction(function()\n" +
         command_lua +
         "    end)\n" +
         sel_clear +
         "spr:saveAs(spr.filename)\n"
         "print(\"OK\")\n";
}

// Optional (x, y, width, height) region scope; width>0 & height>0 enables.
struct RegionArgs {
  bool has = false;
  int x = 0;
  int y = 0;
  int w = 0;
  int h = 0;
};

RegionArgs GetRegion(const json11::Json& args) {
  RegionArgs r;
  r.x = ArgInt(args, "x");
  r.y = ArgInt(args, "y");
  r.w = ArgInt(args, "width");
  r.h = ArgInt(args, "height");
  r.has = r.w > 0 && r.h > 0;
  return r;
}

ToolResult OutlineNative(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index", 1);
  std::string color = ArgString(args, "color", "#000000");
  std::string place = ArgString(args, "place", "outside");
  std::string matrix = ArgString(args, "matrix", "circle");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  int r = 0, g = 0, b = 0;
  if (!ParseRgb(color, &r, &g, &b))
    return Err("Invalid color (expected #RRGGBB)");
  if (place != "outside" && place != "inside")
    return Err("place must be 'outside' or 'inside'");
  if (matrix != "circle" && matrix != "square")
    return Err("matrix must be 'circle' or 'square'");

  std::string cmd =
      "        app.command.Outline{ui=false, color=Color{r=" +
      std::to_string(r) + ", g=" + std::to_string(g) + ", b=" +
      std::to_string(b) +
      ", a=255}, place=\"" + place + "\", matrix=\"" + matrix +
      "\"}\n";
  RegionArgs region = GetRegion(args);
  std::string script = BuildNativeCommandScript(
      cmd, layer_name, frame_index, region.has, region.x, region.y,
      region.w, region.h);

  return RunCheckedMsg(
      script, filename,
      "Outlined (" + place + ", " + matrix + ") " +
          (layer_name.empty() ? "active layer" : layer_name) + " in " +
          filename,
      "Failed to outline");
}

ToolResult AdjustHslNative(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index", 1);
  int hue = ArgInt(args, "hue", 0);
  int saturation = ArgInt(args, "saturation", 0);
  int lightness = ArgInt(args, "lightness", 0);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (hue < -180 || hue > 180)
    return Err("hue must be -180..180");
  if (saturation < -100 || saturation > 100 ||
      lightness < -100 || lightness > 100)
    return Err("saturation and lightness must be -100..100");

  std::string cmd =
      "        app.command.HueSaturation{ui=false, hue=" +
      std::to_string(hue) + ", saturation=" + std::to_string(saturation) +
      ", lightness=" + std::to_string(lightness) + ", alpha=0}\n";
  RegionArgs region = GetRegion(args);
  std::string script = BuildNativeCommandScript(
      cmd, layer_name, frame_index, region.has, region.x, region.y,
      region.w, region.h);

  return RunCheckedMsg(
      script, filename,
      "Adjusted HSL on " +
          (layer_name.empty() ? "active layer" : layer_name) + " in " +
          filename,
      "Failed to adjust HSL");
}

ToolResult AdjustBrightnessContrast(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index", 1);
  int brightness = ArgInt(args, "brightness", 0);
  int contrast = ArgInt(args, "contrast", 0);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (brightness < -100 || brightness > 100 ||
      contrast < -100 || contrast > 100)
    return Err("brightness and contrast must be -100..100");

  std::string cmd =
      "        app.command.BrightnessContrast{ui=false, brightness=" +
      std::to_string(brightness) + ", contrast=" +
      std::to_string(contrast) + "}\n";
  RegionArgs region = GetRegion(args);
  std::string script = BuildNativeCommandScript(
      cmd, layer_name, frame_index, region.has, region.x, region.y,
      region.w, region.h);

  return RunCheckedMsg(
      script, filename,
      "Adjusted brightness/contrast on " +
          (layer_name.empty() ? "active layer" : layer_name) + " in " +
          filename,
      "Failed to adjust brightness/contrast");
}

ToolResult InvertColors(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index", 1);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  std::string cmd = "        app.command.InvertColor{ui=false}\n";
  RegionArgs region = GetRegion(args);
  std::string script = BuildNativeCommandScript(
      cmd, layer_name, frame_index, region.has, region.x, region.y,
      region.w, region.h);

  return RunCheckedMsg(
      script, filename,
      "Inverted colours on " +
          (layer_name.empty() ? "active layer" : layer_name) + " in " +
          filename,
      "Failed to invert");
}

ToolResult ApplyConvolution(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string matrix = ArgString(args, "matrix");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index", 1);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (!IsConvolutionMatrix(matrix))
    return Err("Unknown matrix '" + matrix +
               "'; call list_convolution_matrices for the " +
               std::to_string(kConvolutionMatrixCount) +
               " valid names");

  std::string cmd =
      "        app.command.ConvolutionMatrix{ui=false, fromResource=\"" +
      LuaEscape(matrix) + "\"}\n";
  RegionArgs region = GetRegion(args);
  std::string script = BuildNativeCommandScript(
      cmd, layer_name, frame_index, region.has, region.x, region.y,
      region.w, region.h);

  return RunCheckedMsg(
      script, filename,
      "Applied convolution '" + matrix + "' on " +
          (layer_name.empty() ? "active layer" : layer_name) + " in " +
          filename,
      "Failed to apply convolution");
}

ToolResult ListConvolutionMatrices(const json11::Json& args) {
  (void)args;
  std::vector<std::string> names(kConvolutionMatrices,
                                 kConvolutionMatrices +
                                     kConvolutionMatrixCount);
  std::sort(names.begin(), names.end());
  json11::Json::array out;
  for (const auto& name : names)
    out.push_back(name);
  return ToolResult{false, json11::Json(out).dump()};
}

ToolResult ExtractPalette(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  int max_colors = ArgInt(args, "max_colors", 16);
  bool with_alpha = ArgBool(args, "with_alpha", false);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (max_colors < 1 || max_colors > 256)
    return Err("max_colors must be 1..256");

  std::string wa = with_alpha ? "true" : "false";
  std::string script =
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "app.transaction(function()\n"
      "    app.command.ColorQuantization{ui=false, maxColors=" +
      std::to_string(max_colors) + ", withAlpha=" + wa + "}\n"
      "end)\n"
      "spr:saveAs(spr.filename)\n"
      "local pal = spr.palettes[1]\n"
      "for i = 0, #pal - 1 do\n"
      "    local c = pal:getColor(i)\n"
      "    print(string.format(\"PALETTE:#%02X%02X%02X\", c.red, c.green, c.blue))\n"
      "end\n"
      "print(\"OK\")\n";

  ProcessResult pr =
      AsepriteProcess::RunLuaScriptChecked(script, filename, 0);
  if (!pr.success)
    return Err("Failed to extract palette: " +
               (pr.timed_out ? pr.error
                             : (pr.error.empty() ? pr.output : pr.error)));

  json11::Json::array colors;
  for (const auto& line : SplitLines(pr.output)) {
    if (line.rfind("PALETTE:", 0) == 0)
      colors.push_back(line.substr(8));
  }
  json11::Json::object obj;
  obj["colors"] = colors;
  obj["count"] = static_cast<int>(colors.size());
  return ToolResult{false, json11::Json(obj).dump()};
}

}  // namespace

void RegisterSelectFxTools(ToolRegistry* registry) {
  registry->Add(
      "move_region",
      "Cut a rectangular region of pixels and paste it at a new position. "
      "Coordinates are sprite-global; the source area is left transparent "
      "and fully transparent source pixels do not overwrite the "
      "destination.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Layer to operate on")},
                  {"frame_index",
                   SchemaProp("integer", "Frame index starting at 1")},
                  {"x", SchemaProp("integer", "Left edge of the source region")},
                  {"y", SchemaProp("integer", "Top edge of the source region")},
                  {"width", SchemaProp("integer", "Region width")},
                  {"height", SchemaProp("integer", "Region height")},
                  {"dest_x", SchemaProp("integer", "New left edge")},
                  {"dest_y", SchemaProp("integer", "New top edge")}},
                 {"filename", "layer_name", "frame_index", "x", "y",
                  "width", "height", "dest_x", "dest_y"}),
      MoveRegion);

  registry->Add(
      "copy_region",
      "Copy a rectangular region of pixels to another position, layer, "
      "or frame. Fully transparent source pixels do not overwrite the "
      "destination; the destination cel is created when missing.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Source layer")},
                  {"frame_index",
                   SchemaProp("integer", "Source frame index starting at 1")},
                  {"x", SchemaProp("integer", "Left edge of the source region")},
                  {"y", SchemaProp("integer", "Top edge of the source region")},
                  {"width", SchemaProp("integer", "Region width")},
                  {"height", SchemaProp("integer", "Region height")},
                  {"dest_x", SchemaProp("integer", "Left edge of the destination")},
                  {"dest_y", SchemaProp("integer", "Top edge of the destination")},
                  {"target_layer_name",
                   SchemaProp("string",
                              "Destination layer (default: same as source)")},
                  {"target_frame_index",
                   SchemaProp("integer",
                              "Destination frame (default: same as source)")}},
                 {"filename", "layer_name", "frame_index", "x", "y",
                  "width", "height", "dest_x", "dest_y"}),
      CopyRegion);

  registry->Add(
      "erase_region",
      "Erase (make transparent) a rectangular region of pixels.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Layer to operate on")},
                  {"frame_index",
                   SchemaProp("integer", "Frame index starting at 1")},
                  {"x", SchemaProp("integer", "Left edge of the region")},
                  {"y", SchemaProp("integer", "Top edge of the region")},
                  {"width", SchemaProp("integer", "Region width")},
                  {"height", SchemaProp("integer", "Region height")}},
                 {"filename", "layer_name", "frame_index", "x", "y",
                  "width", "height"}),
      EraseRegion);

  registry->Add(
      "erase_color",
      "Make all pixels of a given color transparent (like a magic "
      "eraser), with optional per-channel tolerance.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Layer to operate on")},
                  {"frame_index",
                   SchemaProp("integer", "Frame index starting at 1")},
                  {"color",
                   SchemaProp("string", "Hex color to erase, e.g. #FF00FF")},
                  {"tolerance",
                   SchemaProp("integer",
                              "Per-channel tolerance 0-255 (0 = exact)")}},
                 {"filename", "layer_name", "frame_index", "color"}),
      EraseColor);

  registry->Add(
      "outline_native",
      "Native Aseprite Outline around opaque pixels (app.command."
      "Outline): inside/outside placement plus a circle/square brush.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name",
                   SchemaProp("string", "Layer to outline (empty = active)")},
                  {"frame_index", SchemaProp("integer", "1-based frame")},
                  {"color", SchemaProp("string", "Outline color #RRGGBB")},
                  {"place",
                   SchemaProp("string", "\"outside\" or \"inside\"")},
                  {"matrix",
                   SchemaProp("string", "\"circle\" or \"square\"")}},
                 {"filename"}),
      OutlineNative);

  registry->Add(
      "adjust_hsl_native",
      "Native Hue/Saturation/Lightness filter (engine-quality "
      "app.command.HueSaturation).",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name",
                   SchemaProp("string", "Layer to adjust (empty = active)")},
                  {"frame_index", SchemaProp("integer", "1-based frame")},
                  {"hue", SchemaProp("integer", "Degrees, -180..180")},
                  {"saturation",
                   SchemaProp("integer", "-100..100")},
                  {"lightness", SchemaProp("integer", "-100..100")},
                  {"x", SchemaProp("integer", "Optional region left")},
                  {"y", SchemaProp("integer", "Optional region top")},
                  {"width", SchemaProp("integer", "Optional region width")},
                  {"height",
                   SchemaProp("integer", "Optional region height")}},
                 {"filename"}),
      AdjustHslNative);

  registry->Add(
      "adjust_brightness_contrast",
      "Native Brightness/Contrast filter (app.command."
      "BrightnessContrast).",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name",
                   SchemaProp("string", "Layer to adjust (empty = active)")},
                  {"frame_index", SchemaProp("integer", "1-based frame")},
                  {"brightness", SchemaProp("integer", "-100..100")},
                  {"contrast", SchemaProp("integer", "-100..100")},
                  {"x", SchemaProp("integer", "Optional region left")},
                  {"y", SchemaProp("integer", "Optional region top")},
                  {"width", SchemaProp("integer", "Optional region width")},
                  {"height",
                   SchemaProp("integer", "Optional region height")}},
                 {"filename"}),
      AdjustBrightnessContrast);

  registry->Add(
      "invert_colors",
      "Native colour inversion (app.command.InvertColor).",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name",
                   SchemaProp("string", "Layer to invert (empty = active)")},
                  {"frame_index", SchemaProp("integer", "1-based frame")},
                  {"x", SchemaProp("integer", "Optional region left")},
                  {"y", SchemaProp("integer", "Optional region top")},
                  {"width", SchemaProp("integer", "Optional region width")},
                  {"height",
                   SchemaProp("integer", "Optional region height")}},
                 {"filename"}),
      InvertColors);

  registry->Add(
      "apply_convolution",
      "Native convolution filter (blur / sharpen / edge / emboss ...) "
      "via app.command.ConvolutionMatrix; see "
      "list_convolution_matrices for valid matrix names.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"matrix",
                   SchemaProp("string",
                              "Built-in matrix name, e.g. blur-3x3")},
                  {"layer_name",
                   SchemaProp("string", "Layer to filter (empty = active)")},
                  {"frame_index", SchemaProp("integer", "1-based frame")},
                  {"x", SchemaProp("integer", "Optional region left")},
                  {"y", SchemaProp("integer", "Optional region top")},
                  {"width", SchemaProp("integer", "Optional region width")},
                  {"height",
                   SchemaProp("integer", "Optional region height")}},
                 {"filename", "matrix"}),
      ApplyConvolution);

  registry->Add(
      "list_convolution_matrices",
      "List the built-in convolution-matrix names usable with "
      "apply_convolution. Returns a JSON array of resource names.",
      MakeSchema({}),
      ListConvolutionMatrices);

  registry->Add(
      "extract_palette",
      "Build an OPTIMAL palette from the sprite via native "
      "ColorQuantization, write it to the sprite, and return it. "
      "Mutates the sprite's palette; sprite must be in RGB mode.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"max_colors",
                   SchemaProp("integer", "Palette size cap, 1..256")},
                  {"with_alpha",
                   SchemaProp("boolean", "Include alpha when quantizing")}},
                 {"filename"}),
      ExtractPalette);
}

}  // namespace aseprite_mcp

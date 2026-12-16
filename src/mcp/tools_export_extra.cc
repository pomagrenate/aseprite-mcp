// Aseprite MCP server (C++)
// Copyright (C) 2026  Igara Studio S.A.
//
// This program is distributed under the terms of
// the End-User License Agreement for Aseprite.

#include <algorithm>
#include <cmath>
#include <filesystem>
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

// ---- Well-known retro/pixel-art palettes (port of palette.py) ---------

const std::pair<const char*, const char*> kPalettePresets[] = {
    {"gameboy",
     "#0F380F,#306230,#8BAC0F,#9BBC0F"},
    {"monochrome", "#000000,#FFFFFF"},
    {"grayscale_4", "#000000,#555555,#AAAAAA,#FFFFFF"},
    {"cga", "#000000,#55FFFF,#FF55FF,#FFFFFF"},
    {"pico8",
     "#000000,#1D2B53,#7E2553,#008751,"
     "#AB5236,#5F574F,#C2C3C7,#FFF1E8,"
     "#FF004D,#FFA300,#FFEC27,#00E436,"
     "#29ADFF,#83769C,#FF77A8,#FFCCAA"},
    {"c64",
     "#000000,#FFFFFF,#880000,#AAFFEE,"
     "#CC44CC,#00CC55,#0000AA,#EEEE77,"
     "#DD8855,#664400,#FF7777,#333333,"
     "#777777,#AAFF66,#0088FF,#BBBBBB"},
    {"dawnbringer16",
     "#140C1C,#442434,#30346D,#4E4A4E,"
     "#854C30,#346524,#D04648,#757161,"
     "#597DCE,#D27D2C,#8595A1,#6DAA2C,"
     "#D2AA99,#6DC2CA,#DAD45E,#DEEED6"},
    {"dawnbringer32",
     "#000000,#222034,#45283C,#663931,"
     "#8F563B,#DF7126,#D9A066,#EEC39A,"
     "#FBF236,#99E550,#6ABE30,#37946E,"
     "#4B692F,#524B24,#323C39,#3F3F74,"
     "#306082,#5B6EE1,#639BFF,#5FCDE4,"
     "#CBDBFC,#FFFFFF,#9BADB7,#847E87,"
     "#696A6A,#595652,#76428A,#AC3232,"
     "#D95763,#D77BBA,#8F974A,#8A6F30"},
};

// Splits a comma-separated preset into hex strings.
std::vector<std::string> SplitColors(const std::string& csv) {
  std::vector<std::string> out;
  size_t pos = 0;
  while (pos <= csv.size()) {
    size_t comma = csv.find(',', pos);
    out.push_back(csv.substr(
        pos, comma == std::string::npos ? std::string::npos : comma - pos));
    if (comma == std::string::npos)
      break;
    pos = comma + 1;
  }
  return out;
}

// Finds a preset by name (case-insensitive); -1 when unknown.
int FindPreset(const std::string& preset) {
  std::string lower = preset;
  for (char& c : lower)
    if (c >= 'A' && c <= 'Z')
      c = static_cast<char>(c - 'A' + 'a');
  for (size_t i = 0; i < sizeof(kPalettePresets) / sizeof(kPalettePresets[0]);
       ++i)
    if (lower == kPalettePresets[i].first)
      return static_cast<int>(i);
  return -1;
}

// ---- Shared helpers ----------------------------------------------------

const json11::Json* ObjField(const json11::Json& obj, const char* key) {
  if (!obj.is_object())
    return nullptr;
  auto it = obj.object_items().find(key);
  if (it == obj.object_items().end())
    return nullptr;
  return &it->second;
}

std::string ObjString(const json11::Json& obj, const char* key) {
  const json11::Json* v = ObjField(obj, key);
  return (v && v->type() == json11::Json::STRING) ? v->string_value()
                                                 : std::string();
}

int ObjInt(const json11::Json& obj, const char* key, int fallback = 0) {
  const json11::Json* v = ObjField(obj, key);
  return (v && v->is_number()) ? v->int_value() : fallback;
}

// Builds the Lua batch script that replaces the sprite palette with the
// given list of hex colors (shared by apply_palette_preset).
std::string BuildSetPaletteScript(const std::vector<std::string>& colors) {
  std::string entries;
  int i = 0;
  for (const auto& hex : colors) {
    int r, g, b, a;
    ParseHexColor(hex, &r, &g, &b, &a);
    entries += "    pal:setColor(" + std::to_string(i) + ", Color(" +
               std::to_string(r) + ", " + std::to_string(g) + ", " +
               std::to_string(b) + "))\n";
    ++i;
  }
  return "local spr = app.activeSprite\n"
         "if not spr then print(\"ERROR:No active sprite\") return end\n"
         "local pal = Palette(" + std::to_string(colors.size()) + ")\n" +
         entries +
         "spr:setPalette(pal)\n"
         "spr:saveAs(spr.filename)\n"
         "print(\"OK\")\n";
}

// ---- export.py tools not already ported --------------------------------

ToolResult ExportLayers(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string output_dir = ArgString(args, "output_directory");
  bool include_hidden = ArgBool(args, "include_hidden");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  std::string trav = RejectTraversal(output_dir);
  if (!trav.empty())
    return Err(trav);

  namespace fs = std::filesystem;
  std::error_code ec;
  fs::create_directories(output_dir, ec);

  std::vector<std::string> cmd = {"--batch"};
  if (include_hidden)
    cmd.push_back("--all-layers");
  cmd.push_back("--split-layers");
  cmd.push_back(filename);
  cmd.push_back("--save-as");
  cmd.push_back((fs::path(output_dir) / "{layer}.png").string());

  ProcessResult r = AsepriteProcess::Run(cmd, 0);
  if (!r.success)
    return Err("Failed to export layers: " +
               (r.error.empty() ? r.output : r.error));

  std::vector<std::string> produced;
  for (const auto& entry : fs::directory_iterator(output_dir, ec)) {
    if (entry.is_regular_file() &&
        entry.path().extension() == ".png")
      produced.push_back(entry.path().filename().string());
  }
  std::sort(produced.begin(), produced.end());
  if (produced.empty())
    return Err("Failed to export layers: Aseprite exited 0 but wrote no "
               "PNG files");
  std::string msg = "Layers exported to " + output_dir + ": ";
  for (size_t i = 0; i < produced.size(); ++i) {
    if (i)
      msg += ", ";
    msg += produced[i];
  }
  return Ok(msg);
}

ToolResult ImportImageAsLayer(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string image_path = ArgString(args, "image_path");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index", 1);
  int x = ArgInt(args, "x");
  int y = ArgInt(args, "y");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (!FileExists(image_path))
    return Err("Image " + image_path + " not found");

  namespace fs = std::filesystem;
  std::error_code ec;
  fs::path abs = fs::absolute(image_path, ec);
  if (!ec)
    abs = abs.lexically_normal();
  std::string safe_image = LuaEscape(abs.generic_string());

  std::string script = std::string(kFindLayerLua) +
      kNormalizeCelLua +
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "local idx = " + std::to_string(frame_index) + "\n"
      "if idx < 1 or idx > #spr.frames then print(\"ERROR:Frame index "
      "out of range\") return end\n"
      "\n"
      "local src = Image{ fromFile = \"" + safe_image + "\" }\n"
      "if not src then print(\"ERROR:Could not load image\") return end\n"
      "\n"
      "local target = find_layer(spr, \"" + LuaEscape(layer_name) + "\")\n"
      "app.transaction(function()\n"
      "    if not target then\n"
      "        target = spr:newLayer()\n"
      "        target.name = \"" + LuaEscape(layer_name) + "\"\n"
      "    end\n"
      "    local cel = normalize_cel(spr, target, spr.frames[idx], "
      "true)\n"
      "    cel.image:drawImage(src, Point(" + std::to_string(x) + ", " +
      std::to_string(y) + "))\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Image " + image_path + " imported onto '" +
                        layer_name + "' frame " +
                        std::to_string(frame_index) + " in " + filename);
}

// ---- palette.py tools not already ported -------------------------------

ToolResult RemapColorsInCelRange(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int start_frame = ArgInt(args, "start_frame", 1);
  int end_frame = ArgInt(args, "end_frame", 1);
  bool create_missing = ArgBool(args, "create_missing_cels");
  bool has_source = false;
  int source_frame_index = 0;
  if (args.is_object()) {
    auto it = args.object_items().find("source_frame_index");
    if (it != args.object_items().end() && it->second.is_number()) {
      has_source = true;
      source_frame_index = it->second.int_value();
    }
  }
  std::vector<json11::Json> mappings;
  if (args.is_object()) {
    auto it = args.object_items().find("mappings");
    if (it != args.object_items().end() && it->second.is_array())
      mappings = it->second.array_items();
  }
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (mappings.empty())
    return Err("Mappings list cannot be empty");

  std::string mapping_lua;
  for (const auto& m : mappings) {
    int sr, sg, sb, sa, dr, dg, db, da;
    std::string from = ObjString(m, "from");
    std::string to = ObjString(m, "to");
    if (!ParseHexColor(from, &sr, &sg, &sb, &sa) ||
        !ParseHexColor(to, &dr, &dg, &db, &da))
      return Err("Mappings must use #RRGGBB colors");
    if (!mapping_lua.empty())
      mapping_lua += ", ";
    mapping_lua += "{" + std::to_string(sr) + "," + std::to_string(sg) +
                   "," + std::to_string(sb) + "," + std::to_string(dr) +
                   "," + std::to_string(dg) + "," + std::to_string(db) +
                   "}";
  }

  std::string script =
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "local start_idx = " + std::to_string(start_frame) + "\n"
      "local end_idx = " + std::to_string(end_frame) + "\n"
      "if start_idx < 1 or end_idx > #spr.frames or start_idx > end_idx "
      "then\n"
      "    print(\"ERROR:Frame range out of bounds\") return\n"
      "end\n"
      "\n" +
      std::string(kFindLayerLua) +
      "local target = find_layer(spr, \"" + LuaEscape(layer_name) + "\")\n"
      "if not target then print(\"ERROR:Layer not found\") return end\n"
      "\n"
      "local source_frame = " +
      (has_source ? std::to_string(source_frame_index) : "nil") + "\n"
      "if source_frame == nil then\n"
      "    source_frame = start_idx\n"
      "end\n"
      "if source_frame < 1 or source_frame > #spr.frames then\n"
      "    print(\"ERROR:Source frame out of range\") return\n"
      "end\n"
      "\n"
      "local map = { " + mapping_lua + " }\n"
      "\n"
      "app.transaction(function()\n"
      "    for fi = start_idx, end_idx do\n"
      "        local frame = spr.frames[fi]\n"
      "        local cel = target:cel(frame)\n"
      "        if not cel and " +
      std::string(create_missing ? "true" : "false") + " then\n"
      "            local source_cel = target:cel(spr.frames[source_frame])\n"
      "            if source_cel then\n"
      "                local img = source_cel.image:clone()\n"
      "                cel = spr:newCel(target, frame, img, "
      "source_cel.position)\n"
      "            else\n"
      "                local img = Image(spr.width, spr.height, "
      "spr.colorMode)\n"
      "                cel = spr:newCel(target, frame, img, Point(0, 0))\n"
      "            end\n"
      "        end\n"
      "        if cel then\n"
      "            local img = cel.image\n"
      "            for y = 0, img.height - 1 do\n"
      "                for x = 0, img.width - 1 do\n"
      "                    local c = img:getPixel(x, y)\n"
      "                    local r = app.pixelColor.rgbaR(c)\n"
      "                    local g = app.pixelColor.rgbaG(c)\n"
      "                    local b = app.pixelColor.rgbaB(c)\n"
      "                    local a = app.pixelColor.rgbaA(c)\n"
      "                    if a > 0 then\n"
      "                        for _, m in ipairs(map) do\n"
      "                            if r == m[1] and g == m[2] and b == m[3] "
      "then\n"
      "                                local nc = app.pixelColor.rgba(m[4], "
      "m[5], m[6], a)\n"
      "                                img:putPixel(x, y, nc)\n"
      "                                break\n"
      "                            end\n"
      "                        end\n"
      "                    end\n"
      "                end\n"
      "            end\n"
      "        end\n"
      "    end\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Remapped colors on '" + layer_name + "' frames " +
                        std::to_string(start_frame) + "-" +
                        std::to_string(end_frame) + " in " + filename);
}

ToolResult ListPalettePresets(const json11::Json& args) {
  (void)args;
  json11::Json::object obj;
  for (const auto& p : kPalettePresets)
    obj[p.first] = json11::Json(SplitColors(p.second));
  return ToolResult{false, json11::Json(obj).dump()};
}

ToolResult ApplyPalettePreset(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string preset = ArgString(args, "preset");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  int preset_idx = FindPreset(preset);
  if (preset_idx < 0) {
    std::string names;
    for (size_t i = 0; i < sizeof(kPalettePresets) / sizeof(kPalettePresets[0]);
         ++i) {
      if (i)
        names += ", ";
      names += kPalettePresets[i].first;
    }
    return Err("Unknown preset '" + preset +
               "'. Available: " + names);
  }
  std::vector<std::string> colors =
      SplitColors(kPalettePresets[preset_idx].second);

  ProcessResult r =
      AsepriteProcess::RunLuaScriptChecked(BuildSetPaletteScript(colors),
                                           filename, 0);
  if (!r.success)
    return Err("aseprite failed: " +
               (r.timed_out ? r.error
                            : (r.error.empty() ? r.output : r.error)));
  return Ok("Palette preset '" + preset + "' (" +
            std::to_string(colors.size()) + " colors) applied to " +
            filename);
}

// colorsys.rgb_to_hls / hls_to_rgb ports (h,l,s and r,g,b in [0,1]).
void RgbToHls(double r, double g, double b, double* h, double* l, double* s) {
  double maxc = std::max({r, g, b});
  double minc = std::min({r, g, b});
  double lv = (minc + maxc) / 2.0;
  if (minc == maxc) {
    *h = 0.0;
    *s = 0.0;
    *l = lv;
    return;
  }
  double sv = (lv <= 0.5) ? (maxc - minc) / (maxc + minc)
                          : (maxc - minc) / (2.0 - maxc - minc);
  double rc = (maxc - r) / (maxc - minc);
  double gc = (maxc - g) / (maxc - minc);
  double bc = (maxc - b) / (maxc - minc);
  double hv;
  if (r == maxc)
    hv = bc - gc;
  else if (g == maxc)
    hv = 2.0 + rc - bc;
  else
    hv = 4.0 + gc - rc;
  *h = std::fmod(hv / 6.0 + 1.0, 1.0);
  *l = lv;
  *s = sv;
}

double HueToRgb(double m1, double m2, double h) {
  h = std::fmod(h, 1.0);
  if (h < 0)
    h += 1.0;
  if (h * 6 < 1)
    return m1 + (m2 - m1) * h * 6;
  if (h * 2 < 1)
    return m2;
  if (h * 3 < 2)
    return m1 + (m2 - m1) * (2.0 / 3.0 - h) * 6;
  return m1;
}

void HlsToRgb(double h, double l, double s, double* r, double* g, double* b) {
  if (s == 0.0) {
    *r = *g = *b = l;
    return;
  }
  double m2 = (l <= 0.5) ? l * (1.0 + s) : l + s - l * s;
  double m1 = 2.0 * l - m2;
  double third = 1.0 / 3.0;
  *r = HueToRgb(m1, m2, h + third);
  *g = HueToRgb(m1, m2, h);
  *b = HueToRgb(m1, m2, h - third);
}

ToolResult GenerateColorRamp(const json11::Json& args) {
  std::string base_color = ArgString(args, "base_color");
  int steps = ArgInt(args, "steps", 5);
  double hue_shift = ArgDouble(args, "hue_shift_degrees", 20);
  double lightness_range = ArgDouble(args, "lightness_range", 0.5);

  int br, bg, bb, ba;
  if (!ParseHexColor(base_color, &br, &bg, &bb, &ba))
    return Err("Invalid color value: " + base_color);
  if (steps < 2 || steps > 16)
    return Err("steps must be between 2 and 16");
  if (lightness_range < 0 || lightness_range > 1)
    return Err("lightness_range must be between 0 and 1");

  double h, l, s;
  RgbToHls(br / 255.0, bg / 255.0, bb / 255.0, &h, &l, &s);

  std::string ramp_json = "[";
  double mid = (steps - 1) / 2.0;
  for (int i = 0; i < steps; ++i) {
    // t in [-0.5, 0.5]: negative = shadow side, positive = highlight.
    double t = static_cast<double>(i) - mid;
    t /= (steps - 1);
    double nh = std::fmod(h - t * (hue_shift / 360.0) + 1.0, 1.0);
    double nl = std::min(1.0, std::max(0.0, l + t * lightness_range));
    double ns = std::min(1.0, std::max(0.0, s - t * 0.15));
    double nr, ng, nb;
    HlsToRgb(nh, nl, ns, &nr, &ng, &nb);
    char hex[8];
    std::snprintf(hex, sizeof(hex), "#%02X%02X%02X",
                  static_cast<int>(std::lround(nr * 255)),
                  static_cast<int>(std::lround(ng * 255)),
                  static_cast<int>(std::lround(nb * 255)));
    if (i)
      ramp_json += ",";
    ramp_json += "\"";
    ramp_json += hex;
    ramp_json += "\"";
  }
  ramp_json += "]";
  return ToolResult{false, ramp_json};
}

ToolResult QuantizeToPalette(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int start_frame = ArgInt(args, "start_frame", 1);
  int end_frame = ArgInt(args, "end_frame", 0);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  std::string script = std::string(kFindLayerLua) +
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "local ok, pal = pcall(function() return spr.palettes[1] end)\n"
      "if not ok or not pal or #pal == 0 then print(\"ERROR:No palette\") "
      "return end\n"
      "\n"
      "local start_idx = " + std::to_string(start_frame) + "\n"
      "local end_idx = " + std::to_string(end_frame) + "\n"
      "if end_idx < 1 then end_idx = #spr.frames end\n"
      "if start_idx < 1 or end_idx > #spr.frames or start_idx > end_idx "
      "then\n"
      "    print(\"ERROR:Frame range out of bounds\") return\n"
      "end\n"
      "\n"
      "local layers = {}\n"
      "if \"" + LuaEscape(layer_name) + "\" ~= \"\" then\n"
      "    local target = find_layer(spr, \"" + LuaEscape(layer_name) +
      "\")\n"
      "    if not target then print(\"ERROR:Layer not found\") return "
      "end\n"
      "    table.insert(layers, target)\n"
      "else\n"
      "    for _, layer in ipairs(spr.layers) do\n"
      "        if layer.isImage then table.insert(layers, layer) end\n"
      "    end\n"
      "end\n"
      "\n"
      "local colors = {}\n"
      "for i = 0, #pal - 1 do\n"
      "    local c = pal:getColor(i)\n"
      "    table.insert(colors, {c.red, c.green, c.blue})\n"
      "end\n"
      "\n"
      "local cache = {}\n"
      "local function nearest(r, g, b)\n"
      "    local key = r * 65536 + g * 256 + b\n"
      "    local hit = cache[key]\n"
      "    if hit then return hit end\n"
      "    local best, best_d = colors[1], math.huge\n"
      "    for _, c in ipairs(colors) do\n"
      "        local dr, dg, db = r - c[1], g - c[2], b - c[3]\n"
      "        local d = dr * dr + dg * dg + db * db\n"
      "        if d < best_d then best, best_d = c, d end\n"
      "    end\n"
      "    cache[key] = best\n"
      "    return best\n"
      "end\n"
      "\n"
      "local count = 0\n"
      "app.transaction(function()\n"
      "    for _, layer in ipairs(layers) do\n"
      "        for fi = start_idx, end_idx do\n"
      "            local cel = layer:cel(spr.frames[fi])\n"
      "            if cel then\n"
      "                local img = cel.image\n"
      "                for py = 0, img.height - 1 do\n"
      "                    for px = 0, img.width - 1 do\n"
      "                        local v = img:getPixel(px, py)\n"
      "                        local a = app.pixelColor.rgbaA(v)\n"
      "                        if a > 0 then\n"
      "                            local r = app.pixelColor.rgbaR(v)\n"
      "                            local g = app.pixelColor.rgbaG(v)\n"
      "                            local b = app.pixelColor.rgbaB(v)\n"
      "                            local c = nearest(r, g, b)\n"
      "                            if c[1] ~= r or c[2] ~= g or c[3] ~= b "
      "then\n"
      "                                img:putPixel(px, py, "
      "app.pixelColor.rgba(c[1], c[2], c[3], a))\n"
      "                                count = count + 1\n"
      "                            end\n"
      "                        end\n"
      "                    end\n"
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
    return Err("Failed to quantize: " +
               (r.error.empty() ? r.output : r.error));

  std::string count = "?";
  for (const auto& line : SplitLines(r.output)) {
    if (line.rfind("COUNT:", 0) == 0)
      count = line.substr(6);
  }
  return Ok("Quantized " + count + " pixels to the palette in " +
            filename);
}

}  // namespace

void RegisterExportExtraTools(ToolRegistry* registry) {
  registry->Add(
      "export_layers",
      "Export each layer as its own PNG named <layer>.png.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"output_directory",
                   SchemaProp("string", "Output directory")},
                  {"include_hidden",
                   SchemaProp("boolean", "Include hidden layers")}},
                 {"filename", "output_directory"}),
      ExportLayers);

  registry->Add(
      "import_image_as_layer",
      "Import an image file (PNG, etc.) into a layer of the sprite; the "
      "layer is created if it does not exist.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"image_path", SchemaProp("string", "Image to import")},
                  {"layer_name", SchemaProp("string", "Target layer")},
                  {"frame_index", SchemaProp("integer", "1-based frame")},
                  {"x", SchemaProp("integer", "Image left offset")},
                  {"y", SchemaProp("integer", "Image top offset")}},
                 {"filename", "image_path", "layer_name"}),
      ImportImageAsLayer);

  registry->Add(
      "remap_colors_in_cel_range",
      "Remap colors in a layer across a frame range using explicit "
      "from/to hex mappings.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Layer to remap")},
                  {"start_frame", SchemaProp("integer", "First frame")},
                  {"end_frame", SchemaProp("integer", "Last frame")},
                  {"mappings", SchemaProp("array",
                                          "[{from:#RRGGBB,to:#RRGGBB}]")},
                  {"create_missing_cels",
                   SchemaProp("boolean", "Create missing cels")},
                  {"source_frame_index",
                   SchemaProp("integer", "Source frame for new cels")}},
                 {"filename", "layer_name", "start_frame", "end_frame",
                  "mappings"}),
      RemapColorsInCelRange);

  registry->Add(
      "list_palette_presets",
      "List the built-in retro palette presets with their colors (JSON).",
      MakeSchema({}, {}),
      ListPalettePresets);

  registry->Add(
      "apply_palette_preset",
      "Set the sprite palette to a built-in retro preset (pixels keep "
      "their colors; use quantize_to_palette to snap them).",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"preset", SchemaProp("string", "Preset name")}},
                 {"filename", "preset"}),
      ApplyPalettePreset);

  registry->Add(
      "generate_color_ramp",
      "Generate a hue-shifted shading ramp (dark to light) from a base "
      "color; returns a JSON array of hex colors.",
      MakeSchema({{"base_color", SchemaProp("string", "Base hex color")},
                  {"steps", SchemaProp("integer", "Ramp length 2-16")},
                  {"hue_shift_degrees",
                   SchemaProp("number", "Total hue rotation")},
                  {"lightness_range",
                   SchemaProp("number", "Lightness span 0-1")}},
                 {"base_color"}),
      GenerateColorRamp);

  registry->Add(
      "quantize_to_palette",
      "Snap every pixel to the nearest color in the sprite's palette.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name",
                   SchemaProp("string", "Layer or '' for all top-level")},
                  {"start_frame", SchemaProp("integer", "First frame")},
                  {"end_frame",
                   SchemaProp("integer", "Last frame, 0 = last")}},
                 {"filename"}),
      QuantizeToPalette);
}

}  // namespace aseprite_mcp

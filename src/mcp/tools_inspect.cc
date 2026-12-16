// Aseprite MCP server (C++)
// Copyright (C) 2026  Igara Studio S.A.
//
// This program is distributed under the terms of
// the End-User License Agreement for Aseprite.
//
// Inspection / analysis / transform tools ported from the Python MCP
// reference (analysis.py, scene.py, transform.py, quality.py and the
// get_composite_rect tool of pixel_read.py). Image-producing tools
// (view_sprite, render_onion_skin) are intentionally not ported: this
// protocol is text-only.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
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

// ---------------------------------------------------------------------------
// Shared helpers
// ---------------------------------------------------------------------------

// Lua preamble: renders frame n of the (cloned, flattened) sprite into a
// canvas-sized RGB image honouring layer visibility, opacity and blend
// modes (port of the reference _render_source).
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

// Reads RGBA pixels of a frame (composited, or of one layer when named)
// via ORIGIN:/ROW: lines of 8-hex-digit cells (port of the reference
// _read_pixels). Returns false on failure.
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

// Parses "", "3", "1-4" or "1,3,6-8" into 1-based frame numbers
// (port of the reference _parse_frame_list). An empty spec yields an
// empty list, which the Lua side expands to all frames.
std::string ParseFrameList(const std::string& spec,
                           std::vector<int>* picked) {
  picked->clear();
  std::string trimmed = spec;
  size_t first = trimmed.find_first_not_of(" \t");
  if (first == std::string::npos)
    return "";
  trimmed = trimmed.substr(first);
  size_t last = trimmed.find_last_not_of(" \t");
  trimmed = trimmed.substr(0, last + 1);

  size_t pos = 0;
  while (pos <= trimmed.size()) {
    size_t comma = trimmed.find(',', pos);
    std::string part = trimmed.substr(
        pos, comma == std::string::npos ? std::string::npos
                                        : comma - pos);
    size_t a0 = part.find_first_not_of(" \t");
    size_t a1 = part.find_last_not_of(" \t");
    part = (a0 == std::string::npos) ? "" : part.substr(a0, a1 - a0 + 1);
    pos = (comma == std::string::npos) ? trimmed.size() + 1 : comma + 1;
    if (part.empty())
      return "Invalid frames '" + spec +
             "': use e.g. \"3\", \"1-4\" or \"1,3,6-8\"";

    int a = 0, b = 0;
    size_t dash = part.find('-', 0);
    auto parse_int = [](const std::string& s, int* out) -> bool {
      if (s.empty())
        return false;
      size_t used = 0;
      try {
        *out = std::stoi(s, &used);
      } catch (...) {
        return false;
      }
      return used == s.size();
    };
    if (dash == std::string::npos) {
      if (!parse_int(part, &a))
        return "Invalid frames '" + spec +
               "': use e.g. \"3\", \"1-4\" or \"1,3,6-8\"";
      b = a;
    } else {
      if (!parse_int(part.substr(0, dash), &a) ||
          !parse_int(part.substr(dash + 1), &b))
        return "Invalid frames '" + spec +
               "': use e.g. \"3\", \"1-4\" or \"1,3,6-8\"";
    }
    if (a < 1 || a > b)
      return "Invalid range '" + part +
             "': frames start at 1 and the first must not be after the last";
    if (picked->size() + static_cast<size_t>(b - a + 1) > 1000)
      return "Too many frames; ask for at most 1000";
    for (int f = a; f <= b; ++f) picked->push_back(f);
  }
  // De-duplicate preserving first-seen order (port of dict.fromkeys).
  std::vector<int> unique;
  for (int f : *picked)
    if (std::find(unique.begin(), unique.end(), f) == unique.end())
      unique.push_back(f);
  *picked = unique;
  return "";
}

// Parses "x,y,w,h" into a region (port of parse_region). Returns an
// error message, or "" with has_region=false for an empty value.
std::string ParseRegion(const std::string& value,
                        bool* has_region,
                        int* rx,
                        int* ry,
                        int* rw,
                        int* rh) {
  *has_region = false;
  size_t first = value.find_first_not_of(" \t");
  if (first == std::string::npos)
    return "";
  std::string trimmed = value.substr(first);
  size_t last = trimmed.find_last_not_of(" \t");
  trimmed = trimmed.substr(0, last + 1);

  std::vector<std::string> parts;
  size_t pos = 0;
  while (pos <= trimmed.size()) {
    size_t comma = trimmed.find(',', pos);
    parts.push_back(trimmed.substr(
        pos, comma == std::string::npos ? std::string::npos
                                        : comma - pos));
    if (comma == std::string::npos)
      break;
    pos = comma + 1;
  }
  if (parts.size() != 4)
    return "Invalid region '" + value +
           "': use \"x,y,w,h\" in sprite pixels, e.g. \"8,4,16,12\"";
  int vals[4];
  for (int i = 0; i < 4; ++i) {
    size_t used = 0;
    try {
      vals[i] = std::stoi(parts[i], &used);
    } catch (...) {
      return "Invalid region '" + value +
             "': use \"x,y,w,h\" in sprite pixels, e.g. \"8,4,16,12\"";
    }
    if (used != parts[i].size())
      return "Invalid region '" + value +
             "': use \"x,y,w,h\" in sprite pixels, e.g. \"8,4,16,12\"";
  }
  if (vals[2] <= 0 || vals[3] <= 0)
    return "Invalid region '" + value +
           "': width and height must be > 0";
  *rx = vals[0];
  *ry = vals[1];
  *rw = vals[2];
  *rh = vals[3];
  *has_region = true;
  return "";
}

// Extracts a JSON string array argument.
std::vector<std::string> ArgStringList(const json11::Json& args,
                                       const char* key) {
  std::vector<std::string> out;
  if (!args.is_object())
    return out;
  auto it = args.object_items().find(key);
  if (it == args.object_items().end() ||
      it->second.type() != json11::Json::ARRAY)
    return out;
  for (const auto& v : it->second.array_items())
    if (v.type() == json11::Json::STRING)
      out.push_back(v.string_value());
  return out;
}

// True when args carries a value for key (used for optional ints that
// distinguish "absent" from an explicit value).
bool HasArg(const json11::Json& args, const char* key) {
  if (!args.is_object())
    return false;
  return args.object_items().find(key) != args.object_items().end();
}

// Lua table literal of quoted strings: {"a","b"}.
std::string LuaStringTable(const std::vector<std::string>& names) {
  std::string out = "{";
  for (size_t i = 0; i < names.size(); ++i) {
    if (i)
      out += ",";
    out += "\"" + LuaEscape(names[i]) + "\"";
  }
  return out + "}";
}

// Runs a checked script and unwraps ERROR: failures into a ToolResult.
ToolResult RunCheckedScript(const std::string& script,
                            const std::string& filename,
                            const std::string& fail_prefix,
                            const std::string& ok_message) {
  ProcessResult r =
      AsepriteProcess::RunLuaScriptChecked(script, filename, 0);
  if (!r.success)
    return Err(fail_prefix +
               (r.error.empty() ? r.output : r.error));
  return Ok(ok_message);
}

// ---------------------------------------------------------------------------
// analysis.py: compare_frames, get_bounds, get_color_stats, lint_sprite
// ---------------------------------------------------------------------------

ToolResult CompareFrames(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  int frame_a = ArgInt(args, "frame_a");
  int frame_b = ArgInt(args, "frame_b");
  std::string layer_name = ArgString(args, "layer_name");
  std::string region = ArgString(args, "region");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  bool has_region = false;
  int rx = 0, ry = 0, rw = 0, rh = 0;
  std::string region_err =
      ParseRegion(region, &has_region, &rx, &ry, &rw, &rh);
  if (!region_err.empty())
    return Err(region_err);

  std::string script = std::string(kFindLayerLua) + "\n" +
                       kIsolateLayerLua + R"LUA(
local spr = app.activeSprite
if not spr then print("ERROR:No active sprite") return end

local a = )LUA" + std::to_string(frame_a) + R"LUA(
local b = )LUA" + std::to_string(frame_b) + R"LUA(
if a < 1 or a > #spr.frames or b < 1 or b > #spr.frames then
    print("ERROR:Frame index out of range") return
end

)LUA" + RenderSourceLua(layer_name) + R"LUA(
local img_a = render_frame(a)
local img_b = render_frame(b)

-- Region clipped to the canvas (the whole canvas when none was given).
local x0, y0, x1, y1 = 0, 0, img_a.width - 1, img_a.height - 1
if )LUA" + (has_region ? "true" : "false") + R"LUA( then
    x0, y0 = math.max(0, )LUA" + std::to_string(rx) + "), math.max(0, " +
      std::to_string(ry) + ")\n"
      "    x1, y1 = math.min(x1, " + std::to_string(rx + rw - 1) +
      "), math.min(y1, " + std::to_string(ry + rh - 1) + ")\n"
      "    if x1 < x0 or y1 < y0 then print(\"ERROR:Region is outside the sprite\") return end\n"
      "end\n"
      R"LUA(
local changed = 0
local min_x, min_y = math.huge, math.huge
local max_x, max_y = -1, -1
for py = y0, y1 do
    for px = x0, x1 do
        local va = img_a:getPixel(px, py)
        local vb = img_b:getPixel(px, py)
        local aa = app.pixelColor.rgbaA(va)
        local ab = app.pixelColor.rgbaA(vb)
        local diff
        if aa == 0 and ab == 0 then
            diff = false
        else
            diff = va ~= vb
        end
        if diff then
            changed = changed + 1
            if px < min_x then min_x = px end
            if py < min_y then min_y = py end
            if px > max_x then max_x = px end
            if py > max_y then max_y = py end
        end
    end
end

if changed == 0 then
    -- math.huge has no integer representation for %d
    min_x, min_y, max_x, max_y = 0, 0, -1, -1
end
print(string.format("DIFF:%d,%d,%d,%d,%d,%d,%d",
    changed, (x1 - x0 + 1) * (y1 - y0 + 1), min_x, min_y, max_x, max_y,
    (changed > 0) and 1 or 0))
)LUA";

  ProcessResult r =
      AsepriteProcess::RunLuaScriptChecked(script, filename, 0);
  if (!r.success)
    return Err("Failed to compare frames: " +
               (r.error.empty() ? r.output : r.error));

  for (const auto& line : SplitLines(r.output)) {
    if (line.rfind("DIFF:", 0) != 0)
      continue;
    std::vector<int> parts;
    size_t pos = 5;
    while (pos <= line.size()) {
      size_t comma = line.find(',', pos);
      parts.push_back(std::stoi(line.substr(
          pos, comma == std::string::npos ? std::string::npos
                                          : comma - pos)));
      if (comma == std::string::npos)
        break;
      pos = comma + 1;
    }
    if (parts.size() != 7)
      continue;
    int changed = parts[0];
    int total = parts[1];
    int min_x = parts[2];
    int min_y = parts[3];
    int max_x = parts[4];
    int max_y = parts[5];
    int any_change = parts[6];

    json11::Json::object result;
    result["frame_a"] = frame_a;
    result["frame_b"] = frame_b;
    result["changed_pixels"] = changed;
    result["total_pixels"] = total;
    double percent = total > 0
                         ? std::round(changed * 10000.0 / total) / 100.0
                         : 0.0;
    result["percent_changed"] = percent;
    if (!layer_name.empty())
      result["layer"] = layer_name;
    if (has_region) {
      json11::Json::object rect;
      rect["x"] = rx;
      rect["y"] = ry;
      rect["width"] = rw;
      rect["height"] = rh;
      result["region"] = rect;
    }
    if (any_change) {
      json11::Json::object bounds;
      bounds["x"] = min_x;
      bounds["y"] = min_y;
      bounds["width"] = max_x - min_x + 1;
      bounds["height"] = max_y - min_y + 1;
      result["changed_bounds"] = bounds;
    }
    return ToolResult{false, json11::Json(result).dump()};
  }
  return Err("No diff data returned");
}

ToolResult GetBounds(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  std::string frames = ArgString(args, "frames");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  std::vector<int> picked;
  std::string list_err = ParseFrameList(frames, &picked);
  if (!list_err.empty())
    return Err(list_err);

  std::string picked_lua;
  for (size_t i = 0; i < picked.size(); ++i) {
    if (i)
      picked_lua += ", ";
    picked_lua += std::to_string(picked[i]);
  }

  std::string script = std::string(kFindLayerLua) + "\n" +
                       kIsolateLayerLua + R"LUA(
local spr = app.activeSprite
if not spr then print("ERROR:No active sprite") return end
local picked = { )LUA" + picked_lua + R"LUA( }
if #picked == 0 then
    for i = 1, #spr.frames do picked[i] = i end
end
for _, f in ipairs(picked) do
    if f > #spr.frames then
        print("ERROR:Frame " .. f .. " out of range (sprite has " .. #spr.frames .. " frames)") return
    end
end

)LUA" + RenderSourceLua(layer_name) + R"LUA(
for _, f in ipairs(picked) do
    local r = render_frame(f):shrinkBounds()
    print(string.format("BOUNDS:%d,%d,%d,%d,%d,%d", f, r.x, r.y, r.width, r.height, r.isEmpty and 1 or 0))
end
)LUA";

  ProcessResult r =
      AsepriteProcess::RunLuaScriptChecked(script, filename, 0);
  if (!r.success)
    return Err("Failed to get bounds: " +
               (r.error.empty() ? r.output : r.error));

  json11::Json::array entries;
  for (const auto& line : SplitLines(r.output)) {
    if (line.rfind("BOUNDS:", 0) != 0)
      continue;
    std::vector<int> parts;
    size_t pos = 7;
    while (pos <= line.size()) {
      size_t comma = line.find(',', pos);
      parts.push_back(std::stoi(line.substr(
          pos, comma == std::string::npos ? std::string::npos
                                          : comma - pos)));
      if (comma == std::string::npos)
        break;
      pos = comma + 1;
    }
    if (parts.size() != 6)
      continue;
    json11::Json::object entry;
    entry["frame"] = parts[0];
    if (parts[5]) {
      entry["empty"] = true;
    } else {
      entry["x"] = parts[1];
      entry["y"] = parts[2];
      entry["width"] = parts[3];
      entry["height"] = parts[4];
    }
    entries.push_back(entry);
  }
  if (entries.empty())
    return Err("No bounds data returned");

  json11::Json::object result;
  result["layer"] = layer_name.empty() ? json11::Json() : json11::Json(layer_name);
  result["frames"] = entries;
  return ToolResult{false, json11::Json(result).dump()};
}

ToolResult GetColorStats(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  int frame_index = ArgInt(args, "frame_index", 1);
  int top = ArgInt(args, "top", 16);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (top < 1)
    return Err("top must be >= 1");

  std::string script = std::string(kFlattenFrameLua) + R"LUA(
local spr = app.activeSprite
if not spr then print("ERROR:No active sprite") return end

local idx = )LUA" + std::to_string(frame_index) + R"LUA(
if idx < 1 or idx > #spr.frames then print("ERROR:Frame index out of range") return end

local clone = Sprite(spr)
clone:flatten()
local img = flatten_frame(clone, idx, nil)

local counts = {}
local opaque = 0
for py = 0, img.height - 1 do
    for px = 0, img.width - 1 do
        local v = img:getPixel(px, py)
        if app.pixelColor.rgbaA(v) > 0 then
            opaque = opaque + 1
            local hex = string.format("#%02X%02X%02X",
                app.pixelColor.rgbaR(v),
                app.pixelColor.rgbaG(v),
                app.pixelColor.rgbaB(v))
            counts[hex] = (counts[hex] or 0) + 1
        end
    end
end

local unique = 0
for hex, count in pairs(counts) do
    unique = unique + 1
    print("COLOR:" .. hex .. "," .. count)
end
print("OPAQUE:" .. opaque)
print("UNIQUE:" .. unique)
)LUA";

  ProcessResult r =
      AsepriteProcess::RunLuaScriptChecked(script, filename, 0);
  if (!r.success)
    return Err("Failed to get color stats: " +
               (r.error.empty() ? r.output : r.error));

  std::vector<std::pair<std::string, int>> colors;
  int opaque = 0;
  int unique = 0;
  for (const auto& line : SplitLines(r.output)) {
    if (line.rfind("COLOR:", 0) == 0) {
      size_t comma = line.rfind(',');
      if (comma == std::string::npos)
        continue;
      colors.push_back({line.substr(6, comma - 6),
                        std::stoi(line.substr(comma + 1))});
    } else if (line.rfind("OPAQUE:", 0) == 0) {
      opaque = std::stoi(line.substr(7));
    } else if (line.rfind("UNIQUE:", 0) == 0) {
      unique = std::stoi(line.substr(7));
    }
  }

  std::sort(colors.begin(), colors.end(),
            [](const auto& a, const auto& b) { return a.second > b.second; });
  json11::Json::array top_colors;
  for (size_t i = 0; i < colors.size() && static_cast<int>(i) < top; ++i) {
    json11::Json::object c;
    c["color"] = colors[i].first;
    c["count"] = colors[i].second;
    top_colors.push_back(c);
  }

  json11::Json::object result;
  result["frame"] = frame_index;
  result["unique_colors"] = unique;
  result["opaque_pixels"] = opaque;
  result["top_colors"] = top_colors;
  return ToolResult{false, json11::Json(result).dump()};
}

// Connected groups of opaque pixels (diagonals connect), largest first
// (port of _pieces).
std::vector<std::vector<std::pair<int, int>>> FindPieces(
    const std::vector<std::vector<Rgba>>& rows) {
  int h = static_cast<int>(rows.size());
  int w = h > 0 ? static_cast<int>(rows[0].size()) : 0;
  std::vector<std::vector<bool>> seen(h, std::vector<bool>(w, false));
  constexpr int kDx[8] = {-1, 0, 1, -1, 1, -1, 0, 1};
  constexpr int kDy[8] = {-1, -1, -1, 0, 0, 1, 1, 1};
  std::vector<std::vector<std::pair<int, int>>> pieces;

  for (int sy = 0; sy < h; ++sy) {
    for (int sx = 0; sx < w; ++sx) {
      if (seen[sy][sx] || rows[sy][sx][3] == 0)
        continue;
      seen[sy][sx] = true;
      std::vector<std::pair<int, int>> stack{{sx, sy}};
      std::vector<std::pair<int, int>> piece;
      while (!stack.empty()) {
        auto p = stack.back();
        stack.pop_back();
        piece.push_back(p);
        for (int d = 0; d < 8; ++d) {
          int nx = p.first + kDx[d];
          int ny = p.second + kDy[d];
          if (nx >= 0 && nx < w && ny >= 0 && ny < h && !seen[ny][nx] &&
              rows[ny][nx][3] > 0) {
            seen[ny][nx] = true;
            stack.push_back({nx, ny});
          }
        }
      }
      pieces.push_back(piece);
    }
  }
  std::sort(pieces.begin(), pieces.end(),
            [](const auto& a, const auto& b) { return a.size() > b.size(); });
  return pieces;
}

ToolResult LintSprite(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  int frame_index = ArgInt(args, "frame_index", 1);
  std::string layer_name = ArgString(args, "layer_name");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  std::vector<std::vector<Rgba>> rows;
  std::string error;
  if (!ReadPixels(filename, frame_index, layer_name, 0, 0, 0, 0, &rows,
                  &error))
    return Err("Failed to lint sprite: " + error);

  int h = static_cast<int>(rows.size());
  int w = h > 0 ? static_cast<int>(rows[0].size()) : 0;
  auto pieces = FindPieces(rows);

  constexpr int kLintMaxListed = 50;
  json11::Json::array detached;
  json11::Json::array lone;
  int detached_count = 0;
  int lone_count = 0;

  // pieces[1:] in reverse = smallest first (skip index 0, the largest).
  for (size_t i = pieces.size(); i-- > 1;) {
    const auto& piece = pieces[i];
    if (piece.size() == 1) {
      ++lone_count;
      if (static_cast<int>(lone.size()) < kLintMaxListed) {
        json11::Json::object p;
        p["x"] = piece[0].first;
        p["y"] = piece[0].second;
        lone.push_back(p);
      }
      continue;
    }
    ++detached_count;
    if (static_cast<int>(detached.size()) < kLintMaxListed) {
      int min_x = piece[0].first, min_y = piece[0].second;
      int max_x = min_x, max_y = min_y;
      for (const auto& p : piece) {
        min_x = std::min(min_x, p.first);
        min_y = std::min(min_y, p.second);
        max_x = std::max(max_x, p.first);
        max_y = std::max(max_y, p.second);
      }
      json11::Json::object d;
      d["x"] = min_x;
      d["y"] = min_y;
      d["width"] = max_x - min_x + 1;
      d["height"] = max_y - min_y + 1;
      d["pixels"] = static_cast<int>(piece.size());
      detached.push_back(d);
    }
  }

  // Orphan pixels: opaque pixels whose colour matches none of their 8
  // opaque neighbours.
  json11::Json::array orphans;
  int orphan_count = 0;
  constexpr int kNx[8] = {-1, 0, 1, -1, 1, -1, 0, 1};
  constexpr int kNy[8] = {-1, -1, -1, 0, 0, 1, 1, 1};
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      const Rgba& c = rows[y][x];
      if (c[3] == 0)
        continue;
      std::vector<Rgba> opaque_neighbours;
      for (int d = 0; d < 8; ++d) {
        int nx = x + kNx[d];
        int ny = y + kNy[d];
        if (nx >= 0 && nx < w && ny >= 0 && ny < h &&
            rows[ny][nx][3] > 0)
          opaque_neighbours.push_back(rows[ny][nx]);
      }
      if (opaque_neighbours.empty())
        continue;
      bool match = false;
      for (const auto& n : opaque_neighbours)
        if (n == c) {
          match = true;
          break;
        }
      if (match)
        continue;
      ++orphan_count;
      if (static_cast<int>(orphans.size()) < kLintMaxListed) {
        char hex[8];
        std::snprintf(hex, sizeof(hex), "#%02X%02X%02X", c[0], c[1], c[2]);
        json11::Json::object o;
        o["x"] = x;
        o["y"] = y;
        o["color"] = hex;
        orphans.push_back(o);
      }
    }
  }

  size_t opaque_pixels = 0;
  for (const auto& piece : pieces)
    opaque_pixels += piece.size();

  json11::Json::object result;
  result["frame"] = frame_index;
  result["layer"] = layer_name.empty() ? json11::Json() : json11::Json(layer_name);
  result["opaque_pixels"] = static_cast<int>(opaque_pixels);
  result["pieces"] = static_cast<int>(pieces.size());
  result["main_piece_pixels"] =
      pieces.empty() ? 0 : static_cast<int>(pieces[0].size());
  result["detached_count"] = detached_count;
  result["detached"] = detached;
  result["lone_pixel_count"] = lone_count;
  result["lone_pixels"] = lone;
  result["orphan_pixel_count"] = orphan_count;
  result["orphan_pixels"] = orphans;
  return ToolResult{false, json11::Json(result).dump()};
}

// ---------------------------------------------------------------------------
// pixel_read.py: get_composite_rect
// ---------------------------------------------------------------------------

ToolResult GetCompositeRect(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  int x = ArgInt(args, "x");
  int y = ArgInt(args, "y");
  int width = ArgInt(args, "width");
  int height = ArgInt(args, "height");
  int frame_index = ArgInt(args, "frame_index", 1);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (width <= 0 || height <= 0)
    return Err("Width and height must be > 0");

  int x_end = x + width - 1;
  int y_end = y + height - 1;
  std::string script = std::string(kFlattenFrameLua) + R"LUA(
local spr = app.activeSprite
if not spr then print("ERROR:No active sprite") return end
local idx = )LUA" + std::to_string(frame_index) + R"LUA(
if idx < 1 or idx > #spr.frames then print("ERROR:Frame index out of range") return end
local clone = Sprite(spr)
clone:flatten()
local img = flatten_frame(clone, idx, nil)
local iw, ih = img.width, img.height
for py = )LUA" + std::to_string(y) + ", " + std::to_string(y_end) + R"LUA( do
    for px = )LUA" + std::to_string(x) + ", " + std::to_string(x_end) + R"LUA( do
        local r, g, b, a = 0, 0, 0, 0
        if px >= 0 and py >= 0 and px < iw and py < ih then
            local pv = img:getPixel(px, py)
            r = app.pixelColor.rgbaR(pv)
            g = app.pixelColor.rgbaG(pv)
            b = app.pixelColor.rgbaB(pv)
            a = app.pixelColor.rgbaA(pv)
        end
        print(string.format("PIXEL:%d,%d,%d,%d,%d,%d", px, py, r, g, b, a))
    end
end
)LUA";

  ProcessResult r =
      AsepriteProcess::RunLuaScript(script, filename, 0);
  if (!r.success)
    return Err("Failed to read composite pixels: " +
               (r.error.empty() ? r.output : r.error));

  json11::Json::array pixels;
  for (const auto& line : SplitLines(r.output)) {
    if (line.rfind("ERROR:", 0) == 0)
      return Err("Failed to read composite pixels: " + line.substr(6));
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

// ---------------------------------------------------------------------------
// transform.py: flip_layer, rotate_layer, resize_canvas, crop_canvas
// ---------------------------------------------------------------------------

ToolResult FlipLayer(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index");
  std::string direction = ArgString(args, "direction", "horizontal");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (direction != "horizontal" && direction != "vertical")
    return Err("direction must be 'horizontal' or 'vertical'");

  std::string script = R"LUA(
local spr = app.activeSprite
if not spr then print("ERROR:No active sprite") return end

local idx = )LUA" + std::to_string(frame_index) + R"LUA(
if idx < 1 or idx > #spr.frames then print("ERROR:Frame index out of range") return end

)LUA" + kFindLayerLua + "\n" + R"LUA(
local target = find_layer(spr, ")LUA" + LuaEscape(layer_name) + R"LUA(")
if not target then print("ERROR:Layer not found") return end

local cel = target:cel(spr.frames[idx])
if not cel then print("ERROR:No cel at that layer/frame") return end

app.transaction(function()
    local img = cel.image
    local w = img.width
    local h = img.height
    local flip_horizontal = )LUA" + (direction == "horizontal" ? "true" : "false") +
      R"LUA(

    local pixels = {}
    for py = 0, h - 1 do
        pixels[py] = {}
        for px = 0, w - 1 do
            pixels[py][px] = img:getPixel(px, py)
        end
    end

    for py = 0, h - 1 do
        for px = 0, w - 1 do
            if flip_horizontal then
                img:putPixel(px, py, pixels[py][w - 1 - px])
            else
                img:putPixel(px, py, pixels[h - 1 - py][px])
            end
        end
    end
end)

spr:saveAs(spr.filename)
print("OK")
)LUA";

  return RunCheckedScript(script, filename, "Failed to flip layer: ",
                          "Layer '" + layer_name + "' flipped " + direction +
                              "ly in " + filename);
}

ToolResult RotateLayer(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index");
  int angle = ArgInt(args, "angle", 90);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (angle != 90 && angle != 180 && angle != 270)
    return Err("angle must be 90, 180, or 270");

  std::string rotate_lua;
  if (angle == 180) {
    rotate_lua = R"LUA(
        local w = img.width
        local h = img.height
        local pixels = {}
        for py = 0, h - 1 do
            pixels[py] = {}
            for px = 0, w - 1 do
                pixels[py][px] = img:getPixel(px, py)
            end
        end
        for py = 0, h - 1 do
            for px = 0, w - 1 do
                img:putPixel(px, py, pixels[h - 1 - py][w - 1 - px])
            end
        end
)LUA";
  } else if (angle == 90) {
    // 90° clockwise: (px, py) → (old_h-1-py, px) in new image
    // (new_w=old_h, new_h=old_w)
    rotate_lua = R"LUA(
        local old_w = img.width
        local old_h = img.height
        local new_img = Image(old_h, old_w, img.colorMode)
        for py = 0, old_h - 1 do
            for px = 0, old_w - 1 do
                new_img:putPixel(old_h - 1 - py, px, img:getPixel(px, py))
            end
        end
        cel.image = new_img
)LUA";
  } else {
    // 270° clockwise (= 90° CCW): (px, py) → (py, old_w-1-px) in new
    // image (new_w=old_h, new_h=old_w)
    rotate_lua = R"LUA(
        local old_w = img.width
        local old_h = img.height
        local new_img = Image(old_h, old_w, img.colorMode)
        for py = 0, old_h - 1 do
            for px = 0, old_w - 1 do
                new_img:putPixel(py, old_w - 1 - px, img:getPixel(px, py))
            end
        end
        cel.image = new_img
)LUA";
  }

  std::string script = R"LUA(
local spr = app.activeSprite
if not spr then print("ERROR:No active sprite") return end

local idx = )LUA" + std::to_string(frame_index) + R"LUA(
if idx < 1 or idx > #spr.frames then print("ERROR:Frame index out of range") return end

)LUA" + kFindLayerLua + "\n" + R"LUA(
local target = find_layer(spr, ")LUA" + LuaEscape(layer_name) + R"LUA(")
if not target then print("ERROR:Layer not found") return end

local cel = target:cel(spr.frames[idx])
if not cel then print("ERROR:No cel at that layer/frame") return end

app.transaction(function()
    local img = cel.image
)LUA" + rotate_lua + R"LUA(end)

spr:saveAs(spr.filename)
print("OK")
)LUA";

  return RunCheckedScript(script, filename, "Failed to rotate layer: ",
                          "Layer '" + layer_name + "' rotated " +
                              std::to_string(angle) +
                              "° clockwise in " + filename);
}

// ---------------------------------------------------------------------------
// scene.py: copy_layers_between_sprites
// ---------------------------------------------------------------------------

ToolResult CopyLayersBetweenSprites(const json11::Json& args) {
  std::string source_filename = ArgString(args, "source_filename");
  std::string target_filename = ArgString(args, "target_filename");
  std::vector<std::string> layer_names =
      ArgStringList(args, "layer_names");
  bool replace = ArgBool(args, "replace", true);
  bool create_missing_frames =
      ArgBool(args, "create_missing_frames", true);

  ToolResult pre = RequireFile(source_filename);
  if (pre.is_error)
    return pre;
  pre = RequireFile(target_filename);
  if (pre.is_error)
    return pre;
  if (layer_names.empty())
    return Err("Layer names list cannot be empty");
  std::string trav = RejectTraversal(source_filename);
  if (trav.empty())
    trav = RejectTraversal(target_filename);
  if (!trav.empty())
    return Err(trav);

  auto norm_path = [](std::string p) {
    for (char& c : p)
      if (c == '\\')
        c = '/';
    return p;
  };
  std::string src_path = LuaEscape(norm_path(source_filename));
  std::string dst_path = LuaEscape(norm_path(target_filename));
  std::string layers_lua = LuaStringTable(layer_names);

  std::string script = R"LUA(
    local src = app.open(")LUA" + src_path + R"LUA(")
    if not src then print("ERROR:Source sprite not opened") return end
    local dst = app.open(")LUA" + dst_path + R"LUA(")
    if not dst then print("ERROR:Target sprite not opened") return end

)LUA" + kFindLayerLua + R"LUA(

    local names = )LUA" + layers_lua + R"LUA(
    local missing = {}
    local valid = {}
    for _, name in ipairs(names) do
        if find_layer(src, name) then
            table.insert(valid, name)
        else
            table.insert(missing, name)
        end
    end
    if #valid == 0 then
        print("ERROR:None of the requested layers exist in the source: " .. table.concat(missing, ", ")) return
    end

    app.transaction(function()
        if )LUA" + (create_missing_frames ? "true" : "false") +
      R"LUA( then
            while #dst.frames < #src.frames do
                dst:newFrame()
            end
        end

        for _, name in ipairs(valid) do
            local src_layer = find_layer(src, name)
            local dst_layer = find_layer(dst, name)
            if not dst_layer then
                dst_layer = dst:newLayer()
                dst_layer.name = name
            end
            if )LUA" + (replace ? "true" : "false") + R"LUA( then
                for i = 1, #dst.frames do
                    local cel = dst_layer:cel(dst.frames[i])
                    if cel then dst:deleteCel(cel) end
                end
            end
            for i = 1, #src.frames do
                if i <= #dst.frames then
                    local src_cel = src_layer:cel(src.frames[i])
                    if src_cel then
                        local dst_cel = dst_layer:cel(dst.frames[i])
                        if dst_cel and )LUA" + (replace ? "true" : "false") +
      R"LUA( then
                            dst:deleteCel(dst_cel)
                            dst_cel = nil
                        end
                        if not dst_cel then
                            local img = src_cel.image:clone()
                            dst:newCel(dst_layer, dst.frames[i], img, src_cel.position)
                        end
                    end
                end
            end
        end
    end)

    dst:saveAs(dst.filename)
    if #missing > 0 then
        print("MISSING:" .. table.concat(missing, ", "))
    end
    print("OK")
)LUA";

  // No target file is opened by the runner: the script opens both
  // sprites itself via app.open.
  ProcessResult r =
      AsepriteProcess::RunLuaScriptChecked(script, "", 0);
  if (!r.success)
    return Err("Failed to copy layers: " +
               (r.error.empty() ? r.output : r.error));

  std::string missing;
  for (const auto& line : SplitLines(r.output)) {
    if (line.rfind("MISSING:", 0) == 0)
      missing = line.substr(8);
  }
  std::string msg = "Layers copied from " + source_filename + " to " +
                    target_filename;
  if (!missing.empty())
    msg += " (skipped missing layers: " + missing + ")";
  return Ok(msg);
}

// ---------------------------------------------------------------------------
// quality.py: ensure_layers_present, validate_scene
// ---------------------------------------------------------------------------

ToolResult EnsureLayersPresent(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::vector<std::string> layer_names = ArgStringList(args, "layer_names");
  int start_frame = ArgInt(args, "start_frame", 1);
  std::string end_lua = HasArg(args, "end_frame")
                            ? std::to_string(ArgInt(args, "end_frame"))
                            : "nil";
  std::string end_label = HasArg(args, "end_frame")
                              ? std::to_string(ArgInt(args, "end_frame"))
                              : "end";
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (layer_names.empty())
    return Err("Layer names list cannot be empty");

  std::string script = R"LUA(
local spr = app.activeSprite
if not spr then print("ERROR:No active sprite") return end

local start_idx = )LUA" + std::to_string(start_frame) + R"LUA(
local end_idx = )LUA" + end_lua + R"LUA(
if end_idx == nil then end_idx = #spr.frames end
if start_idx < 1 or end_idx > #spr.frames or start_idx > end_idx then
    print("ERROR:Frame range out of bounds") return
end

local names = )LUA" + LuaStringTable(layer_names) + R"LUA(
local targets = {}
for _, name in ipairs(names) do
    for _, layer in ipairs(spr.layers) do
        if layer.name == name then
            table.insert(targets, layer)
            break
        end
    end
end
if #targets == 0 then print("ERROR:No layers found") return end

app.transaction(function()
    for fi = start_idx, end_idx do
        local frame = spr.frames[fi]
        for _, layer in ipairs(targets) do
            local cel = layer:cel(frame)
            if not cel then
                local img = Image(spr.width, spr.height, spr.colorMode)
                spr:newCel(layer, frame, img, Point(0, 0))
            end
        end
    end
end)

spr:saveAs(spr.filename)
print("OK")
)LUA";

  return RunCheckedScript(
      script, filename, "Failed to ensure cels: ",
      "Ensured cels for layers " +
          [&] {
            std::string s;
            for (size_t i = 0; i < layer_names.size(); ++i) {
              if (i)
                s += ", ";
              s += layer_names[i];
            }
            return s;
          }() +
          " on frames " + std::to_string(start_frame) + "-" + end_label +
          " in " + filename);
}

ToolResult ValidateScene(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::vector<std::string> required_layers =
      ArgStringList(args, "required_layers");
  int start_frame = ArgInt(args, "start_frame", 1);
  std::string end_lua = HasArg(args, "end_frame")
                            ? std::to_string(ArgInt(args, "end_frame"))
                            : "nil";
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (required_layers.empty())
    return Err("Required layers list cannot be empty");

  // The script emits one JSON document; pass it through verbatim.
  std::string script = R"LUA(
local spr = app.activeSprite
if not spr then print("ERROR:No active sprite") return end

local start_idx = )LUA" + std::to_string(start_frame) + R"LUA(
local end_idx = )LUA" + end_lua + R"LUA(
if end_idx == nil then end_idx = #spr.frames end
if start_idx < 1 or end_idx > #spr.frames or start_idx > end_idx then
    print("ERROR:Frame range out of bounds") return
end

local names = )LUA" + LuaStringTable(required_layers) + R"LUA(
local missing_layers = {}
local missing_cels = {}

local function find_layer(name)
    for _, layer in ipairs(spr.layers) do
        if layer.name == name then return layer end
    end
    return nil
end

for _, name in ipairs(names) do
    local layer = find_layer(name)
    if not layer then
        table.insert(missing_layers, name)
    else
        for fi = start_idx, end_idx do
            local frame = spr.frames[fi]
            if not layer:cel(frame) then
                table.insert(missing_cels, {layer=name, frame=fi})
            end
        end
    end
end

local parts = {}
table.insert(parts, "{")
table.insert(parts, "\"frames\":" .. #spr.frames .. ",")
table.insert(parts, "\"range\":{\"start\":" .. start_idx .. ",\"end\":" .. end_idx .. "},")
table.insert(parts, "\"missing_layers\":[")
for i, name in ipairs(missing_layers) do
    table.insert(parts, "\"" .. name .. "\"")
    if i < #missing_layers then table.insert(parts, ",") end
end
table.insert(parts, "],")
table.insert(parts, "\"missing_cels\":[")
for i, entry in ipairs(missing_cels) do
    table.insert(parts, '{"layer":"' .. entry.layer .. '","frame":' .. entry.frame .. '}')
    if i < #missing_cels then table.insert(parts, ",") end
end
table.insert(parts, "]}")
print(table.concat(parts))
)LUA";

  ProcessResult r =
      AsepriteProcess::RunLuaScriptChecked(script, filename, 0);
  if (!r.success)
    return Err("Failed to validate scene: " +
               (r.error.empty() ? r.output : r.error));

  std::string out = r.output;
  while (!out.empty() &&
         (out.back() == '\n' || out.back() == '\r' || out.back() == ' '))
    out.pop_back();
  return ToolResult{false, out};
}

}  // namespace

void RegisterInspectTools(ToolRegistry* registry) {
  registry->Add(
      "compare_frames",
      "Compare two frames and report how much they differ (changed "
      "pixels, percent, bounding box of the changed region).",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"frame_a", SchemaProp("integer", "First frame (1-based)")},
                  {"frame_b", SchemaProp("integer", "Second frame (1-based)")},
                  {"layer_name", SchemaProp("string", "Layer/group or '' for visible composite")},
                  {"region", SchemaProp("string", "\"x,y,w,h\" or '' for whole frame")}},
                 {"filename", "frame_a", "frame_b"}),
      CompareFrames);

  registry->Add(
      "get_bounds",
      "Report the bounding box of non-transparent pixels per frame "
      "(JSON).",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Layer/group or '' for composite")},
                  {"frames", SchemaProp("string", "\"3\", \"1-4\" or \"1,3,6-8\"; '' = all")}},
                 {"filename"}),
      GetBounds);

  registry->Add(
      "get_color_stats",
      "Histogram the opaque colours of a frame: unique count, opaque "
      "pixels, top colours (JSON).",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"frame_index", SchemaProp("integer", "1-based frame")},
                  {"top", SchemaProp("integer", "How many top colours to list")}},
                 {"filename"}),
      GetColorStats);

  registry->Add(
      "lint_sprite",
      "Find detached pixel groups, lone pixels and orphan pixels with "
      "exact coordinates (JSON).",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"frame_index", SchemaProp("integer", "1-based frame")},
                  {"layer_name", SchemaProp("string", "Layer/group or '' for composite")}},
                 {"filename"}),
      LintSprite);

  registry->Add(
      "get_composite_rect",
      "Read the VISIBLE RGBA pixels over a rectangle (all visible "
      "layers composited) as a JSON array.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"x", SchemaProp("integer", "Left of region")},
                  {"y", SchemaProp("integer", "Top of region")},
                  {"width", SchemaProp("integer", "Region width")},
                  {"height", SchemaProp("integer", "Region height")},
                  {"frame_index", SchemaProp("integer", "1-based frame")}},
                 {"filename", "x", "y", "width", "height"}),
      GetCompositeRect);

  registry->Add(
      "flip_layer",
      "Flip a layer's cel image horizontally or vertically on one "
      "frame.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Layer name")},
                  {"frame_index", SchemaProp("integer", "1-based frame")},
                  {"direction", SchemaProp("string", "\"horizontal\" or \"vertical\"")}},
                 {"filename", "layer_name", "frame_index"}),
      FlipLayer);

  registry->Add(
      "rotate_layer",
      "Rotate a layer's cel image 90, 180 or 270 degrees clockwise on "
      "one frame.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Layer name")},
                  {"frame_index", SchemaProp("integer", "1-based frame")},
                  {"angle", SchemaProp("integer", "90, 180 or 270")}},
                 {"filename", "layer_name", "frame_index"}),
      RotateLayer);

  registry->Add(
      "copy_layers_between_sprites",
      "Copy layers by name from a source sprite to a target sprite, "
      "optionally replacing existing cels and adding missing frames.",
      MakeSchema({{"source_filename", SchemaProp("string", "Source .aseprite file")},
                  {"target_filename", SchemaProp("string", "Target .aseprite file")},
                  {"layer_names", SchemaProp("array", "Layer names to copy")},
                  {"replace", SchemaProp("boolean", "Overwrite existing cels")},
                  {"create_missing_frames", SchemaProp("boolean", "Add frames to target if needed")}},
                 {"source_filename", "target_filename", "layer_names"}),
      CopyLayersBetweenSprites);

  registry->Add(
      "ensure_layers_present",
      "Ensure cels exist for the named layers across a frame range "
      "(creates blank cels where missing).",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_names", SchemaProp("array", "Layer names")},
                  {"start_frame", SchemaProp("integer", "First frame (1-based)")},
                  {"end_frame", SchemaProp("integer", "Last frame (1-based); omit for last frame")}},
                 {"filename", "layer_names"}),
      EnsureLayersPresent);

  registry->Add(
      "validate_scene",
      "Validate presence of layers and cels across a frame range; "
      "returns JSON with missing layers and missing cels.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"required_layers", SchemaProp("array", "Layer names that must exist")},
                  {"start_frame", SchemaProp("integer", "First frame (1-based)")},
                  {"end_frame", SchemaProp("integer", "Last frame (1-based); omit for last frame")}},
                 {"filename", "required_layers"}),
      ValidateScene);
}

}  // namespace aseprite_mcp

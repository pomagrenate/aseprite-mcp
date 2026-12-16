// Aseprite MCP server (C++)
// Copyright (C) 2026  Igara Studio S.A.
//
// This program is distributed under the terms of
// the End-User License Agreement for Aseprite.
//
// View / audit tools ported from the Python MCP reference (view.py,
// analysis.py render_onion_skin/set_onion_skin, quality.py
// audit_animation/animation_sanitize and guide.py
// animation_workflow_guide).
//
// Protocol deviation: this server returns TEXT content only (no MCP
// image blocks). view_sprite and render_onion_skin therefore render
// their PNG to a file and return JSON/text containing the output path
// (an `output_filename` argument; when omitted a file under the system
// temp directory is used). The PIL-drawn titles and ruler coordinate
// labels of the reference view_sprite cannot be reproduced by the
// batch Lua API (there is no font rendering), so panels keep the same
// layout/margins but show checkerboard + pixel grid + ruler tick marks
// without text.

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <map>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "aseprite_process.h"
#include "json11.hpp"
#include "lua.h"
#include "src/mcp/tool_args.h"
#include "src/mcp/tool_registry.h"

namespace aseprite_mcp {
namespace {

// ---- Shared helpers -----------------------------------------------------

std::string ToLower(std::string s) {
  for (char& c : s)
    if (c >= 'A' && c <= 'Z')
      c = static_cast<char>(c - 'A' + 'a');
  return s;
}

std::string Trim(const std::string& s) {
  size_t first = s.find_first_not_of(" \t\r\n");
  if (first == std::string::npos)
    return "";
  size_t last = s.find_last_not_of(" \t\r\n");
  return s.substr(first, last - first + 1);
}

// Strict integer parse (optional surrounding whitespace and sign).
// Returns false when the whole trimmed string is not an integer.
bool ParseIntStrict(const std::string& s, int* out) {
  std::string t = Trim(s);
  if (t.empty())
    return false;
  size_t i = 0;
  if (t[i] == '+' || t[i] == '-')
    ++i;
  if (i == t.size())
    return false;
  for (; i < t.size(); ++i)
    if (t[i] < '0' || t[i] > '9')
      return false;
  try {
    *out = std::stoi(t);
  } catch (...) {
    return false;
  }
  return true;
}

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

// "nil" for an empty list, otherwise {"a","b"} (port of the reference
// `"nil" if not names else "{...}"` pattern).
std::string LuaNilOrStringTable(const std::vector<std::string>& names) {
  return names.empty() ? "nil" : LuaStringTable(names);
}

// Port of quality.py _parse_overlap_pairs: entries "layerA,layerB" or
// "layerC:layerD" become a Lua literal {{"a","b"},...}.
std::string ParseOverlapPairsLua(const std::vector<std::string>& entries) {
  std::string out = "{";
  bool first = true;
  for (const std::string& entry : entries) {
    if (entry.empty())
      continue;
    std::string a, b;
    size_t sep = entry.find(',');
    if (sep != std::string::npos) {
      a = entry.substr(0, sep);
      b = entry.substr(sep + 1);
    } else {
      sep = entry.find(':');
      if (sep == std::string::npos)
        continue;
      a = entry.substr(0, sep);
      b = entry.substr(sep + 1);
    }
    a = Trim(a);
    b = Trim(b);
    if (a.empty() || b.empty())
      continue;
    if (!first)
      out += ",";
    first = false;
    out += "{\"" + LuaEscape(a) + "\",\"" + LuaEscape(b) + "\"}";
  }
  return out + "}";
}

// Port of quality.py _parse_layer_frame_ranges: entries
// "layer:1-8,17-24" become a Lua literal {"layer"={{1,8},{17,24}},...}.
// Later entries for the same layer overwrite earlier ones (dict
// semantics of the reference).
std::string ParseLayerFrameRangesLua(
    const std::vector<std::string>& entries) {
  std::map<std::string, std::vector<std::pair<int, int>>> ranges;
  for (const std::string& entry : entries) {
    if (entry.empty())
      continue;
    size_t sep = entry.find(':');
    if (sep == std::string::npos)
      continue;
    std::string layer = Trim(entry.substr(0, sep));
    if (layer.empty())
      continue;
    std::string rest = entry.substr(sep + 1);
    std::vector<std::pair<int, int>> spans;
    size_t pos = 0;
    while (pos <= rest.size()) {
      size_t comma = rest.find(',', pos);
      std::string span = Trim(rest.substr(
          pos, comma == std::string::npos ? std::string::npos
                                          : comma - pos));
      if (comma == std::string::npos)
        pos = rest.size() + 1;
      else
        pos = comma + 1;
      if (span.empty())
        continue;
      size_t dash = span.find('-', 0);
      if (dash == std::string::npos)
        continue;
      int start = 0, end = 0;
      if (!ParseIntStrict(span.substr(0, dash), &start) ||
          !ParseIntStrict(span.substr(dash + 1), &end))
        continue;
      if (start > 0 && end >= start)
        spans.push_back({start, end});
    }
    if (!spans.empty())
      ranges[layer] = spans;
  }

  std::string out = "{";
  bool first = true;
  for (const auto& kv : ranges) {
    if (!first)
      out += ",";
    first = false;
    out += "\"" + LuaEscape(kv.first) + "\"={";
    for (size_t i = 0; i < kv.second.size(); ++i) {
      if (i)
        out += ",";
      out += "{" + std::to_string(kv.second[i].first) + "," +
             std::to_string(kv.second[i].second) + "}";
    }
    out += "}";
  }
  return out + "}";
}

long CurrentPid() {
#ifdef _WIN32
  return static_cast<long>(GetCurrentProcessId());
#else
  return static_cast<long>(getpid());
#endif
}

std::atomic<int> g_temp_counter{0};

// Default output path for image-producing tools: a PNG under the
// system temp directory (this protocol cannot return image blocks).
std::string DefaultTempPng(const char* prefix) {
  std::error_code ec;
  return (std::filesystem::temp_directory_path(ec) /
          (std::string(prefix) + "_" + std::to_string(CurrentPid()) + "_" +
           std::to_string(g_temp_counter.fetch_add(1)) + ".png"))
      .generic_string();
}

// Resolves an optional output path argument: empty -> temp file,
// otherwise traversal-checked and forced to a .png extension.
// Returns an error ToolResult on rejection.
ToolResult ResolvePngOutput(const std::string& requested,
                            const char* temp_prefix,
                            std::string* out) {
  if (requested.empty()) {
    *out = DefaultTempPng(temp_prefix);
    return ToolResult{};
  }
  std::string trav = RejectTraversal(requested);
  if (!trav.empty())
    return Err(trav);
  std::string path = requested;
  if (ToLower(std::filesystem::path(path).extension().string()) != ".png")
    path += ".png";
  // Create parent directories like the reference (os.makedirs).
  std::error_code ec;
  std::filesystem::path parent = std::filesystem::path(path).parent_path();
  if (!parent.empty())
    std::filesystem::create_directories(parent, ec);
  *out = path;
  return ToolResult{};
}

// Runs a checked script and passes through its (single JSON document)
// output, trimmed of trailing whitespace.
ToolResult RunJsonScript(const std::string& script,
                         const std::string& filename,
                         const std::string& fail_prefix) {
  ProcessResult r =
      AsepriteProcess::RunLuaScriptChecked(script, filename, 0);
  if (!r.success)
    return Err(fail_prefix +
               (r.error.empty() ? r.output : r.error));
  std::string out = r.output;
  while (!out.empty() &&
         (out.back() == '\n' || out.back() == '\r' || out.back() == ' '))
    out.pop_back();
  return ToolResult{false, out};
}

// ---------------------------------------------------------------------------
// view.py: view_sprite
// ---------------------------------------------------------------------------

ToolResult ViewSprite(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string frames = ArgString(args, "frames");
  std::string layer_name = ArgString(args, "layer_name");
  int scale_arg = ArgInt(args, "scale", 0);
  bool grid = ArgBool(args, "grid", true);
  bool rulers = ArgBool(args, "rulers", true);
  std::string output_filename = ArgString(args, "output_filename");
  std::string region = ArgString(args, "region");

  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (scale_arg < 0 || scale_arg > 64)
    return Err("scale must be between 0 (auto) and 64");

  std::string out_path;
  pre = ResolvePngOutput(output_filename, "aseprite_mcp_view", &out_path);
  if (pre.is_error)
    return pre;

  // The whole preview (frame parsing, layout, checkerboard, pixel grid,
  // rulers-as-tick-marks and PNG encoding) runs inside Aseprite's Lua
  // API: the reference composes with PIL, which has no equivalent here.
  // Text titles/ruler labels are omitted (no font API in batch Lua).
  std::string script = std::string(kFindLayerLua) + "\n" +
                       kIsolateLayerLua + R"LUA(
local spr = app.activeSprite
if not spr then print("ERROR:No active sprite") return end

local layer_name = ")LUA" + LuaEscape(layer_name) + R"LUA("
local frames_spec = ")LUA" + LuaEscape(frames) + R"LUA("
local scale_arg = )LUA" + std::to_string(scale_arg) + R"LUA(
local grid_flag = )LUA" + (grid ? "true" : "false") + R"LUA(
local rulers_flag = )LUA" + (rulers ? "true" : "false") + R"LUA(
local region_spec = ")LUA" + LuaEscape(region) + R"LUA("
local out_path = ")LUA" + LuaEscape(out_path) + R"LUA("
local src_name = ")LUA" + LuaEscape(filename) + R"LUA("

-- Constants of the reference implementation.
local MAX_FRAMES = 16
local MAX_COLUMNS = 4
local TARGET_FRAME_PX = 384
local MIN_AUTO_SCALE = 6
local MAX_AUTO_FRAME_PX = 768
local MAX_SHEET_PX = 1568
local MAX_EXPLICIT_PX = 8192
local RULER_W = 30
local RULER_H = 18
local TITLE_H = 18
local GAP = 16

-- Region "x,y,w,h" (port of parse_region): nil when empty, or the
-- four integers; errors are reported as ERROR: lines.
local rx, ry, rw, rh = 0, 0, 0, 0
local has_region = false
if region_spec:match("%S") then
    local _, commas = region_spec:gsub(",", "")
    local parts = {}
    local pos = 1
    while true do
        local c = region_spec:find(",", pos, true)
        if c then
            parts[#parts + 1] = region_spec:sub(pos, c - 1)
            pos = c + 1
        else
            parts[#parts + 1] = region_spec:sub(pos)
            break
        end
    end
    local vals = {}
    local ok = (commas == 3 and #parts == 4)
    if ok then
        for i = 1, 4 do
            local s = parts[i]:match("^%s*([+-]?%d+)%s*$")
            if not s then ok = false break end
            vals[i] = tonumber(s)
        end
    end
    if not ok then
        print("ERROR:Invalid region '" .. region_spec ..
              "': use \"x,y,w,h\" in sprite pixels, e.g. \"8,4,16,12\"")
        return
    end
    rx, ry, rw, rh = vals[1], vals[2], vals[3], vals[4]
    if rw <= 0 or rh <= 0 then
        print("ERROR:Invalid region '" .. region_spec ..
              "': width and height must be > 0")
        return
    end
    has_region = true
end

-- Port of the reference _parse_frames: "", "3", "1-4" or "1,3,6-8"
-- into 1-based frame numbers (empty spec = first MAX_FRAMES frames).
local function parse_frames(spec, total)
    if spec:match("^%s*$") then
        local out = {}
        for i = 1, math.min(total, MAX_FRAMES) do out[i] = i end
        return out
    end
    local raw = {}
    local pos = 1
    while true do
        local c = spec:find(",", pos, true)
        if c then
            raw[#raw + 1] = spec:sub(pos, c - 1)
            pos = c + 1
        else
            raw[#raw + 1] = spec:sub(pos)
            break
        end
    end
    local function pint(s)
        s = s:match("^%s*(.-)%s*$")
        if not s or not s:match("^[+-]?%d+$") then return nil end
        return tonumber(s)
    end
    local invalid = "Invalid frames '" .. spec ..
        "': use e.g. \"3\", \"1-4\" or \"1,3,6-8\""
    local picked = {}
    for _, part0 in ipairs(raw) do
        local part = part0:match("^%s*(.-)%s*$")
        local a, b
        local dash = part:find("-", 1, true)
        if dash then
            a = pint(part:sub(1, dash - 1))
            b = pint(part:sub(dash + 1))
        else
            a = pint(part)
            b = a
        end
        if a == nil or b == nil then return invalid end
        if a > b then
            return "Invalid range '" .. part ..
                "': the first frame must not be after the last"
        end
        for _, f in ipairs({a, b}) do
            if f < 1 or f > total then
                return "Frame " .. f .. " out of range (sprite has " ..
                    total .. " frames)"
            end
        end
        if #picked + (b - a + 1) > MAX_FRAMES then
            return "Too many frames; show at most " .. MAX_FRAMES ..
                " at a time, e.g. frames=\"1-" .. MAX_FRAMES .. "\""
        end
        for f = a, b do picked[#picked + 1] = f end
    end
    -- dict.fromkeys: dedupe preserving first-seen order.
    local seen = {}
    local out = {}
    for _, f in ipairs(picked) do
        if not seen[f] then
            seen[f] = true
            out[#out + 1] = f
        end
    end
    return out
end

local total = #spr.frames
local picked = parse_frames(frames_spec, total)
if type(picked) == "string" then
    print("ERROR:" .. picked)
    return
end

-- Port of the reference _render_source: with a layer name, a clone
-- shows only that layer or group, hidden or not.
local source = spr
if layer_name ~= "" then
    source = Sprite(spr)
    local target = find_layer(source, layer_name)
    if not target then
        print("ERROR:Layer '" .. layer_name .. "' not found")
        return
    end
    isolate_layer(source.layers, target)
end
local function render_frame(frame_idx)
    local img = Image(source.width, source.height, ColorMode.RGB)
    img:drawSprite(source, frame_idx)
    return img
end

local sw, sh = source.width, source.height
local bx0, by0, bx1, by1 = 0, 0, sw, sh
if has_region then
    bx0 = math.max(0, rx)
    by0 = math.max(0, ry)
    bx1 = math.min(sw, rx + rw)
    by1 = math.min(sh, ry + rh)
    if bx1 <= bx0 or by1 <= by0 then
        print("ERROR:Region " .. region_spec .. " is outside the " ..
              sw .. "x" .. sh .. " sprite")
        return
    end
end
local fw, fh = bx1 - bx0, by1 - by0

-- Ports of _margins/_sheet_size/_layout/_label_step.
local function margins(rulers)
    return (rulers and RULER_W or 0), TITLE_H + (rulers and RULER_H or 0)
end
local function sheet_size(fw_, fh_, s, cols, rows, rulers)
    local left, top = margins(rulers)
    local pw = left + fw_ * s
    local ph = top + fh_ * s
    return cols * pw + (cols + 1) * GAP, rows * ph + (rows + 1) * GAP
end
local function layout(n, fw_, fh_, scale0, rulers)
    local longest = math.max(fw_, fh_)
    local start = math.max(1,
        math.floor(TARGET_FRAME_PX / longest),
        math.min(MIN_AUTO_SCALE,
                 math.floor(MAX_AUTO_FRAME_PX / longest)))
    local best_key, best_s, best_cols, best_rows = nil, 1, 1, 1
    for cols = math.min(n, MAX_COLUMNS), 1, -1 do
        local rows = math.ceil(n / cols)
        local s = scale0
        if s == 0 then s = start end
        if scale0 == 0 then
            while s > 1 do
                local w_, h_ = sheet_size(fw_, fh_, s, cols, rows, rulers)
                if math.max(w_, h_) <= MAX_SHEET_PX then break end
                s = s - 1
            end
        end
        local w_, h_ = sheet_size(fw_, fh_, s, cols, rows, rulers)
        local fits = math.max(w_, h_) <= MAX_SHEET_PX
        -- Rank tuple (fits, s, -(cols*rows - n)); strictly greater wins,
        -- so the first (widest) column count wins ties, as in Python.
        local better = false
        if best_key == nil then
            better = true
        else
            local fk = fits and 1 or 0
            if fk ~= best_key[1] then
                better = fk > best_key[1]
            elseif s ~= best_key[2] then
                better = s > best_key[2]
            else
                better = -(cols * rows - n) > best_key[3]
            end
        end
        if better then
            best_key = {fits and 1 or 0, s, -(cols * rows - n)}
            best_s, best_cols, best_rows = s, cols, rows
        end
    end
    return best_s, best_cols, best_rows
end
local function label_step(s)
    for _, step in ipairs({1, 2, 4, 8, 16, 32, 64}) do
        if step * s >= 22 then return step end
    end
    return 128
end

local scale, cols, rows = layout(#picked, fw, fh, scale_arg, rulers_flag)
local sheet_w, sheet_h = sheet_size(fw, fh, scale, cols, rows, rulers_flag)
if math.max(sheet_w, sheet_h) > MAX_EXPLICIT_PX then
    print("ERROR:Image would be larger than " .. MAX_EXPLICIT_PX ..
          " px at " .. scale .. "x; use a smaller scale, fewer frames, " ..
          "or scale=0 to pick one")
    return
end

local left, top = margins(rulers_flag)
local pw = left + fw * scale
local ph = top + fh * scale
local body_w, body_h = fw * scale, fh * scale

local sheet = Image(sheet_w, sheet_h, ColorMode.RGB)
sheet:clear(Color(255, 255, 255))

-- 1-px checkerboard at sprite resolution (parity of sprite coords),
-- built once and nearest-neighbour resized to the panel body size.
local function make_checker(w_, h_, ox, oy)
    local img = Image(w_, h_, ColorMode.RGB)
    local ca = Color(236, 236, 236)
    local cb = Color(250, 250, 250)
    for y = 0, h_ - 1 do
        for x = 0, w_ - 1 do
            if (x + y + ox + oy) % 2 == 0 then
                img:putPixel(x, y, ca)
            else
                img:putPixel(x, y, cb)
            end
        end
    end
    return img
end
local checker = make_checker(fw, fh, bx0, by0)
checker:resize{ width = body_w, height = body_h }

local grid_minor = Color(0, 0, 0, 38)
local grid_major = Color(0, 0, 0, 110)
local tick_color = Color(90, 90, 90)

for idx, n in ipairs(picked) do
    local frame_img = render_frame(n)
    -- Crop to the requested region (drawImage clips at the position).
    local cropped = Image(fw, fh, ColorMode.RGB)
    cropped:drawImage(frame_img, Point(-bx0, -by0))
    cropped:resize{ width = body_w, height = body_h }

    local body = checker:clone()
    body:drawImage(cropped, Point(0, 0), 255, BlendMode.NORMAL)

    if grid_flag and scale >= 4 then
        local lines = Image(body_w, body_h, ColorMode.RGB)
        for x = 1, fw - 1 do
            local col = ((bx0 + x) % 8 == 0) and grid_major or grid_minor
            local px = x * scale
            for yy = 0, body_h - 1 do
                lines:putPixel(px, yy, col)
            end
        end
        for y = 1, fh - 1 do
            local row = ((by0 + y) % 8 == 0) and grid_major or grid_minor
            local py = y * scale
            for xx = 0, body_w - 1 do
                lines:putPixel(xx, py, row)
            end
        end
        body:drawImage(lines, Point(0, 0), 255, BlendMode.NORMAL)
    end

    local panel = Image(pw, ph, ColorMode.RGB)
    panel:clear(Color(255, 255, 255))
    panel:drawImage(body, Point(left, top), 255, BlendMode.NORMAL)

    -- Ruler tick marks (the reference draws numbered labels here; batch
    -- Lua has no font rendering, so only the tick positions remain).
    if rulers_flag then
        local step = label_step(scale)
        local half = math.floor(scale / 2)
        local x = math.ceil(bx0 / step) * step
        while x < bx0 + fw do
            local cx = left + (x - bx0) * scale + half
            if cx >= 0 and cx < pw then
                for yy = TITLE_H + 4, TITLE_H + RULER_H - 4 do
                    panel:putPixel(cx, yy, tick_color)
                end
            end
            x = x + step
        end
        local y = math.ceil(by0 / step) * step
        while y < by0 + fh do
            local cy = top + (y - by0) * scale + half
            if cy >= 0 and cy < ph then
                for xx = 4, RULER_W - 4 do
                    panel:putPixel(xx, cy, tick_color)
                end
            end
            y = y + step
        end
    end

    local slot = idx - 1
    local px0 = GAP + (slot % cols) * (pw + GAP)
    local py0 = GAP + math.floor(slot / cols) * (ph + GAP)
    sheet:drawImage(panel, Point(px0, py0), 255, BlendMode.NORMAL)
end

local saved = sheet:saveAs(out_path)
if not saved then
    print("ERROR:Could not save preview to " .. out_path)
    return
end

local function jstr(s)
    s = tostring(s)
    s = s:gsub("\\", "\\\\")
    s = s:gsub("\"", "\\\"")
    s = s:gsub("\n", "\\n")
    s = s:gsub("\r", "\\r")
    return "\"" .. s .. "\""
end

local shown = {}
for i, n in ipairs(picked) do shown[#shown + 1] = tostring(n) end
local out = "{\"output_path\":" .. jstr(out_path) ..
    ",\"file\":" .. jstr(src_name) ..
    ",\"width\":" .. sw .. ",\"height\":" .. sh ..
    ",\"frames_total\":" .. total ..
    ",\"frames_shown\":[" .. table.concat(shown, ",") .. "]"
if layer_name ~= "" then
    out = out .. ",\"layer\":" .. jstr(layer_name)
end
if has_region then
    out = out .. ",\"region\":{\"x\":" .. bx0 .. ",\"y\":" .. by0 ..
        ",\"width\":" .. fw .. ",\"height\":" .. fh .. "}"
end
out = out .. ",\"scale\":" .. scale ..
    ",\"sheet\":\"" .. sheet_w .. "x" .. sheet_h .. "\""
if math.max(sheet_w, sheet_h) > MAX_SHEET_PX then
    out = out .. ",\"warning\":\"The image is " .. sheet_w .. "x" ..
        sheet_h .. " and may be shrunk on your side; ask for fewer " ..
        "frames to see every pixel.\""
end
out = out .. ",\"note\":\"Text-only MCP: no titles or ruler labels; " ..
    "open output_path to inspect the preview.\"}"
print(out)
)LUA";

  return RunJsonScript(script, filename, "Failed to view sprite: ");
}

// ---------------------------------------------------------------------------
// analysis.py: render_onion_skin
// ---------------------------------------------------------------------------

ToolResult RenderOnionSkin(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  int frame_index = ArgInt(args, "frame_index");
  std::string output_filename = ArgString(args, "output_filename");
  int before = ArgInt(args, "before", 1);
  int after = ArgInt(args, "after", 1);
  int scale = ArgInt(args, "scale", 4);
  int ghost_opacity = ArgInt(args, "ghost_opacity", 100);

  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (scale < 1 || scale > 64)
    return Err("scale must be between 1 and 64");
  if (ghost_opacity < 0 || ghost_opacity > 255)
    return Err("ghost_opacity must be between 0 and 255");
  if (before < 0 || after < 0)
    return Err("before and after must be >= 0");

  std::string out_path;
  pre = ResolvePngOutput(output_filename, "aseprite_mcp_onion", &out_path);
  if (pre.is_error)
    return pre;

  std::string safe_out = LuaEscape(out_path);
  std::string script = std::string(kFlattenFrameLua) + R"LUA(
local spr = app.activeSprite
if not spr then print("ERROR:No active sprite") return end

local idx = )LUA" + std::to_string(frame_index) + R"LUA(
if idx < 1 or idx > #spr.frames then print("ERROR:Frame index out of range") return end

local clone = Sprite(spr)
clone:flatten()

local white = app.pixelColor.rgba(255, 255, 255, 255)
local comp = Image(clone.width, clone.height, ColorMode.RGB)
comp:clear(white)

-- Ghosts: oldest first so closer frames draw on top
for offset = )LUA" + std::to_string(before) + R"LUA(
, 1, -1 do
    local fi = idx - offset
    if fi >= 1 then
        comp:drawImage(flatten_frame(clone, fi, nil), Point(0, 0), )LUA" +
      std::to_string(ghost_opacity) + R"LUA(
, BlendMode.NORMAL)
    end
end
for offset = )LUA" + std::to_string(after) + R"LUA(
, 1, -1 do
    local fi = idx + offset
    if fi <= #clone.frames then
        comp:drawImage(flatten_frame(clone, fi, nil), Point(0, 0), )LUA" +
      std::to_string(ghost_opacity) + R"LUA(
, BlendMode.NORMAL)
    end
end
comp:drawImage(flatten_frame(clone, idx, nil), Point(0, 0), 255, BlendMode.NORMAL)

local big = comp:clone()
big:resize{ width = comp.width * )LUA" + std::to_string(scale) +
      R"LUA(, height = comp.height * )LUA" + std::to_string(scale) + R"LUA( }
local saved = big:saveAs(")LUA" + safe_out + R"LUA(")
if not saved then
    print("ERROR:Could not save onion-skin render")
    return
end
print("OK")
)LUA";

  ProcessResult r =
      AsepriteProcess::RunLuaScriptChecked(script, filename, 0);
  if (!r.success)
    return Err("Failed to render onion skin: " +
               (r.error.empty() ? r.output : r.error));
  return Ok("Onion-skin render of frame " + std::to_string(frame_index) +
            " (-" + std::to_string(before) + "/+" +
            std::to_string(after) + " ghosts) saved to " + out_path +
            " at " + std::to_string(scale) + "x");
}

// ---------------------------------------------------------------------------
// animation.py: set_onion_skin (UI-only setting; no-op in batch mode)
// ---------------------------------------------------------------------------

ToolResult SetOnionSkin(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  bool enabled = ArgBool(args, "enabled", true);
  int before = ArgInt(args, "before", 2);
  int after = ArgInt(args, "after", 2);
  int opacity = ArgInt(args, "opacity", 128);

  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (before < 0 || after < 0)
    return Err("Before/after must be >= 0");
  if (opacity < 0 || opacity > 255)
    return Err("Opacity must be between 0 and 255");

  return Ok("Onion skin settings are UI-only in batch mode; no changes "
            "applied (enabled=" + std::string(enabled ? "true" : "false") +
            ", before=" + std::to_string(before) +
            ", after=" + std::to_string(after) +
            ", opacity=" + std::to_string(opacity) + ")");
}

// ---------------------------------------------------------------------------
// quality.py: audit_animation
// ---------------------------------------------------------------------------

ToolResult AuditAnimation(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  int start_frame = ArgInt(args, "start_frame", 1);
  std::string end_lua = HasArg(args, "end_frame")
                            ? std::to_string(ArgInt(args, "end_frame"))
                            : "nil";
  std::vector<std::string> layer_names = ArgStringList(args, "layer_names");
  std::vector<std::string> overlap_pairs =
      ArgStringList(args, "overlap_pairs");
  std::vector<std::string> layer_frame_ranges =
      ArgStringList(args, "layer_frame_ranges");
  bool report_cels = ArgBool(args, "report_cels", false);
  bool report_bounds = ArgBool(args, "report_bounds", false);
  int max_overlaps = ArgInt(args, "max_overlaps", 200);
  int max_out_of_range = ArgInt(args, "max_out_of_range", 200);

  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (start_frame < 1)
    return Err("Start frame must be >= 1");
  if (HasArg(args, "end_frame") && ArgInt(args, "end_frame") < start_frame)
    return Err("End frame must be >= start frame");
  if (max_overlaps < 0 || max_out_of_range < 0)
    return Err("Max limits must be >= 0");

  // Loop-invariant flags/limits are bound to Lua locals once so the
  // (verbatim) body stays a single raw string literal.
  std::string script = R"LUA(
local spr = app.activeSprite
if not spr then print("ERROR:No active sprite") return end

local start_idx = )LUA" + std::to_string(start_frame) + R"LUA(
local end_idx = )LUA" + end_lua + R"LUA(
if end_idx == nil then end_idx = #spr.frames end
if start_idx < 1 or end_idx > #spr.frames or start_idx > end_idx then
    print("ERROR:Frame range out of bounds") return
end

local REPORT_CELS = )LUA" + (report_cels ? "true" : "false") + R"LUA(
local REPORT_BOUNDS = )LUA" + (report_bounds ? "true" : "false") +
      R"LUA(
local MAX_OVERLAPS_N = )LUA" + std::to_string(max_overlaps) + R"LUA(
local MAX_OUT_OF_RANGE_N = )LUA" + std::to_string(max_out_of_range) +
      R"LUA(

local target_names = )LUA" + LuaNilOrStringTable(layer_names) + R"LUA(
local target_layers = {}
if target_names == nil then
    for _, layer in ipairs(spr.layers) do
        if not layer.isGroup then
            table.insert(target_layers, layer)
        end
    end
else
    for _, name in ipairs(target_names) do
        for _, layer in ipairs(spr.layers) do
            if layer.name == name then
                table.insert(target_layers, layer)
                break
            end
        end
    end
end

local layer_map = {}
for _, layer in ipairs(target_layers) do
    layer_map[layer.name] = layer
end

local pairs = )LUA" + ParseOverlapPairsLua(overlap_pairs) + R"LUA(
local ranges_by_layer = )LUA" + ParseLayerFrameRangesLua(layer_frame_ranges) +
      R"LUA(

local overlaps = {}
local overlaps_total = 0
local overlaps_truncated = false
local out_of_range = {}
local cel_entries = {}
local total_cels = 0

local function esc(s)
    local v = s:gsub("\\", "\\\\")
    v = v:gsub('"', '\\"')
    return v
end

local function in_ranges(layer_name, frame_index)
    local ranges = ranges_by_layer[layer_name]
    if not ranges then return true end
    for _, range in ipairs(ranges) do
        if frame_index >= range[1] and frame_index <= range[2] then
            return true
        end
    end
    return false
end

for fi = start_idx, end_idx do
    local frame = spr.frames[fi]
    local frame_cels = {}

    for _, layer in ipairs(target_layers) do
        local cel = layer:cel(frame)
        if cel then
            total_cels = total_cels + 1
            local img = cel.image
            local pos = cel.position
            if REPORT_CELS then
                if REPORT_BOUNDS then
                    table.insert(frame_cels, {
                        layer = layer.name,
                        x = pos.x,
                        y = pos.y,
                        w = img.width,
                        h = img.height
                    })
                else
                    table.insert(frame_cels, { layer = layer.name })
                end
            end

            if not in_ranges(layer.name, fi) then
                if #out_of_range < MAX_OUT_OF_RANGE_N then
                    table.insert(out_of_range, { frame = fi, layer = layer.name })
                end
            end
        end
    end

    if REPORT_CELS then
        table.insert(cel_entries, { frame = fi, cels = frame_cels })
    end

    for _, pair in ipairs(pairs) do
        local layer_a = layer_map[pair[1]]
        local layer_b = layer_map[pair[2]]
        if layer_a and layer_b then
            local cel_a = layer_a:cel(frame)
            local cel_b = layer_b:cel(frame)
            if cel_a and cel_b then
                local a_pos = cel_a.position
                local b_pos = cel_b.position
                local a_w = cel_a.image.width
                local a_h = cel_a.image.height
                local b_w = cel_b.image.width
                local b_h = cel_b.image.height
                local overlap = a_pos.x < b_pos.x + b_w
                    and a_pos.x + a_w > b_pos.x
                    and a_pos.y < b_pos.y + b_h
                    and a_pos.y + a_h > b_pos.y
                if overlap then
                    overlaps_total = overlaps_total + 1
                    if #overlaps < MAX_OVERLAPS_N then
                        local entry = {
                            frame = fi,
                            a = layer_a.name,
                            b = layer_b.name
                        }
                        if REPORT_BOUNDS then
                            entry.a_bounds = { a_pos.x, a_pos.y, a_w, a_h }
                            entry.b_bounds = { b_pos.x, b_pos.y, b_w, b_h }
                        end
                        table.insert(overlaps, entry)
                    else
                        overlaps_truncated = true
                    end
                end
            end
        end
    end
end

local parts = {}
table.insert(parts, "{")
table.insert(parts, "\"frames\":{\"start\":" .. start_idx .. ",\"end\":" .. end_idx .. "},")
table.insert(parts, "\"summary\":{")
table.insert(parts, "\"total_layers\":" .. #spr.layers .. ",")
table.insert(parts, "\"layers_checked\":" .. #target_layers .. ",")
table.insert(parts, "\"total_cels\":" .. total_cels .. ",")
table.insert(parts, "\"overlaps\":" .. #overlaps .. ",")
table.insert(parts, "\"overlaps_total\":" .. overlaps_total .. ",")
table.insert(parts, "\"overlaps_truncated\":" .. tostring(overlaps_truncated) .. ",")
table.insert(parts, "\"out_of_range\":" .. #out_of_range)
table.insert(parts, "},")

table.insert(parts, "\"overlaps\":[")
for i, entry in ipairs(overlaps) do
    table.insert(parts, "{\"frame\":" .. entry.frame .. ",\"a\":\"" .. esc(entry.a) .. "\",\"b\":\"" .. esc(entry.b) .. "\"")
    if entry.a_bounds then
        table.insert(parts, ",\"a_bounds\":[" .. entry.a_bounds[1] .. "," .. entry.a_bounds[2] .. "," .. entry.a_bounds[3] .. "," .. entry.a_bounds[4] .. "]")
        table.insert(parts, ",\"b_bounds\":[" .. entry.b_bounds[1] .. "," .. entry.b_bounds[2] .. "," .. entry.b_bounds[3] .. "," .. entry.b_bounds[4] .. "]")
    end
    table.insert(parts, "}")
    if i < #overlaps then table.insert(parts, ",") end
end
table.insert(parts, "],")

table.insert(parts, "\"out_of_range\":[")
for i, entry in ipairs(out_of_range) do
    table.insert(parts, "{\"frame\":" .. entry.frame .. ",\"layer\":\"" .. esc(entry.layer) .. "\"}")
    if i < #out_of_range then table.insert(parts, ",") end
end
table.insert(parts, "]")

if REPORT_CELS then
    table.insert(parts, ",\"cels\":[")
    for i, entry in ipairs(cel_entries) do
        table.insert(parts, "{\"frame\":" .. entry.frame .. ",\"cels\":[")
        for j, cel in ipairs(entry.cels) do
            if cel.w then
                table.insert(parts, "{\"layer\":\"" .. esc(cel.layer) .. "\",\"x\":" .. cel.x .. ",\"y\":" .. cel.y .. ",\"w\":" .. cel.w .. ",\"h\":" .. cel.h .. "}")
            else
                table.insert(parts, "{\"layer\":\"" .. esc(cel.layer) .. "\"}")
            end
            if j < #entry.cels then table.insert(parts, ",") end
        end
        table.insert(parts, "]}")
        if i < #cel_entries then table.insert(parts, ",") end
    end
    table.insert(parts, "]")
end

table.insert(parts, "}")
-- batch mode discards Lua `return` values; output must be printed
print(table.concat(parts))
)LUA";

  return RunJsonScript(script, filename, "Failed to audit animation: ");
}

// ---------------------------------------------------------------------------
// quality.py: animation_sanitize
// ---------------------------------------------------------------------------

ToolResult AnimationSanitize(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  int start_frame = ArgInt(args, "start_frame", 1);
  std::string end_lua = HasArg(args, "end_frame")
                            ? std::to_string(ArgInt(args, "end_frame"))
                            : "nil";
  std::vector<std::string> layer_names = ArgStringList(args, "layer_names");
  std::vector<std::string> layer_order = ArgStringList(args, "layer_order");
  std::vector<std::string> layer_frame_ranges =
      ArgStringList(args, "layer_frame_ranges");
  std::vector<std::string> ensure_layers =
      ArgStringList(args, "ensure_layers");
  std::vector<std::string> overlap_pairs =
      ArgStringList(args, "overlap_pairs");
  bool report_bounds = ArgBool(args, "report_bounds", false);
  int max_overlaps = ArgInt(args, "max_overlaps", 200);
  bool ignore_full_canvas =
      ArgBool(args, "ignore_full_canvas_overlaps", true);
  std::string out_of_range_action =
      ArgString(args, "out_of_range_action", "set_opacity_zero");
  int out_of_range_opacity = ArgInt(args, "out_of_range_opacity", 0);
  bool report_only = ArgBool(args, "report_only", false);
  bool include_stats = ArgBool(args, "include_stats", true);

  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (start_frame < 1)
    return Err("Start frame must be >= 1");
  if (HasArg(args, "end_frame") && ArgInt(args, "end_frame") < start_frame)
    return Err("End frame must be >= start frame");
  if (max_overlaps < 0)
    return Err("max_overlaps must be >= 0");
  if (out_of_range_action != "set_opacity_zero" &&
      out_of_range_action != "delete_cels" &&
      out_of_range_action != "none")
    return Err("Unsupported out_of_range_action");
  if (out_of_range_opacity < 0 || out_of_range_opacity > 255)
    return Err("out_of_range_opacity must be 0-255");

  std::string action_lua = LuaEscape(out_of_range_action);

  std::string script = R"LUA(
local spr = app.activeSprite
if not spr then print("ERROR:No active sprite") return end

local start_idx = )LUA" + std::to_string(start_frame) + R"LUA(
local end_idx = )LUA" + end_lua + R"LUA(
if end_idx == nil then end_idx = #spr.frames end
if start_idx < 1 or end_idx > #spr.frames or start_idx > end_idx then
    print("ERROR:Frame range out of bounds") return
end

local REPORT_ONLY = )LUA" + (report_only ? "true" : "false") + R"LUA(
local REPORT_BOUNDS = )LUA" + (report_bounds ? "true" : "false") +
      R"LUA(
local INCLUDE_STATS = )LUA" + (include_stats ? "true" : "false") +
      R"LUA(
local IGNORE_FULL = )LUA" + (ignore_full_canvas ? "true" : "false") +
      R"LUA(
local OUT_OF_RANGE_ACTION = ")LUA" + action_lua + R"LUA("
local OUT_OF_RANGE_OPACITY = )LUA" +
      std::to_string(out_of_range_opacity) + R"LUA(
local MAX_OVERLAPS_N = )LUA" + std::to_string(max_overlaps) + R"LUA(

local target_names = )LUA" + LuaNilOrStringTable(layer_names) + R"LUA(
local target_layers = {}
if target_names == nil then
    for _, layer in ipairs(spr.layers) do
        if not layer.isGroup then
            table.insert(target_layers, layer)
        end
    end
else
    for _, name in ipairs(target_names) do
        for _, layer in ipairs(spr.layers) do
            if layer.name == name then
                table.insert(target_layers, layer)
                break
            end
        end
    end
end

local ranges_by_layer = )LUA" + ParseLayerFrameRangesLua(layer_frame_ranges) +
      R"LUA(
local order_names = )LUA" + LuaNilOrStringTable(layer_order) + R"LUA(
local ensure_names = )LUA" + LuaNilOrStringTable(ensure_layers) + R"LUA(
local pairs = )LUA" + ParseOverlapPairsLua(overlap_pairs) + R"LUA(

local sanitized = {
    reordered = false,
    ensured = 0,
    out_of_range = 0,
    opacity_set = 0,
    deleted = 0
}

local analysis = {
    total_layers = #spr.layers,
    layers_checked = #target_layers,
    total_cels = 0,
    empty_frames = 0,
    inactive_layers = {},
    overlaps = 0
}

local layer_activity = {}
local layer_stats = {}
for _, layer in ipairs(target_layers) do
    layer_activity[layer.name] = 0
    layer_stats[layer.name] = {
        frames_active = 0,
        cel_count = 0,
        full_canvas_cels = 0,
        min_x = nil,
        min_y = nil,
        max_x = nil,
        max_y = nil
    }
end

local overlaps = {}
local overlaps_total = 0
local overlaps_truncated = false
local alerts = {}
local changed = false
local layer_map = {}
for _, layer in ipairs(target_layers) do
    layer_map[layer.name] = layer
end

local function in_ranges(layer_name, frame_index)
    local ranges = ranges_by_layer[layer_name]
    if not ranges then return true end
    for _, range in ipairs(ranges) do
        if frame_index >= range[1] and frame_index <= range[2] then
            return true
        end
    end
    return false
end

app.transaction(function()
    if order_names ~= nil then
        local has_groups = false
        local parent_ref = nil
        for _, layer in ipairs(spr.layers) do
            if layer.isGroup then
                has_groups = true
            end
        end
        for _, layer in ipairs(target_layers) do
            if parent_ref == nil then
                parent_ref = layer.parent
            elseif layer.parent ~= parent_ref then
                has_groups = true
                break
            end
        end
        local ordered = {}
        local seen = {}
        for _, name in ipairs(order_names) do
            for _, layer in ipairs(spr.layers) do
                if layer.name == name and not layer.isGroup and not seen[layer] then
                    table.insert(ordered, layer)
                    seen[layer] = true
                    break
                end
            end
        end
        for _, layer in ipairs(spr.layers) do
            if not layer.isGroup and not seen[layer] then
                table.insert(ordered, layer)
            end
        end
        if not has_groups and not REPORT_ONLY then
            for idx, layer in ipairs(ordered) do
                layer.stackIndex = idx
            end
            changed = true
        end
        sanitized.reordered = not has_groups
    end

    if ensure_names ~= nil then
        for _, name in ipairs(ensure_names) do
            for _, layer in ipairs(spr.layers) do
                if layer.name == name and not layer.isGroup then
                    for fi = start_idx, end_idx do
                        local frame = spr.frames[fi]
                        local cel = layer:cel(frame)
                        if not cel then
                            sanitized.ensured = sanitized.ensured + 1
                            if not REPORT_ONLY then
                                local img = Image(spr.width, spr.height, spr.colorMode)
                                spr:newCel(layer, frame, img, Point(0, 0))
                                changed = true
                            end
                        end
                    end
                    break
                end
            end
        end
    end

    for fi = start_idx, end_idx do
        local has_cel = false
        local frame = spr.frames[fi]
        for _, layer in ipairs(target_layers) do
            local cel = layer:cel(frame)
            if cel then
                has_cel = true
                analysis.total_cels = analysis.total_cels + 1
                layer_activity[layer.name] = (layer_activity[layer.name] or 0) + 1
                local stats = layer_stats[layer.name]
                if stats then
                    stats.cel_count = stats.cel_count + 1
                    stats.frames_active = stats.frames_active + 1
                    local img = cel.image
                    local pos = cel.position
                    local x1 = pos.x
                    local y1 = pos.y
                    local x2 = pos.x + img.width
                    local y2 = pos.y + img.height
                    if img.width == spr.width and img.height == spr.height then
                        stats.full_canvas_cels = stats.full_canvas_cels + 1
                    end
                    if stats.min_x == nil or x1 < stats.min_x then stats.min_x = x1 end
                    if stats.min_y == nil or y1 < stats.min_y then stats.min_y = y1 end
                    if stats.max_x == nil or x2 > stats.max_x then stats.max_x = x2 end
                    if stats.max_y == nil or y2 > stats.max_y then stats.max_y = y2 end
                end
                if not in_ranges(layer.name, fi) then
                    sanitized.out_of_range = sanitized.out_of_range + 1
                    if not REPORT_ONLY then
                        if OUT_OF_RANGE_ACTION == "delete_cels" then
                            spr:deleteCel(cel)
                            sanitized.deleted = sanitized.deleted + 1
                            changed = true
                        elseif OUT_OF_RANGE_ACTION == "set_opacity_zero" then
                            cel.opacity = OUT_OF_RANGE_OPACITY
                            sanitized.opacity_set = sanitized.opacity_set + 1
                            changed = true
                        end
                    end
                end
            end
        end
        if not has_cel then
            analysis.empty_frames = analysis.empty_frames + 1
        end

        if #pairs > 0 then
            for _, pair in ipairs(pairs) do
                local layer_a = layer_map[pair[1]]
                local layer_b = layer_map[pair[2]]
                if layer_a and layer_b then
                    local cel_a = layer_a:cel(frame)
                    local cel_b = layer_b:cel(frame)
                    if cel_a and cel_b then
                        local skip_overlap = false
                        if IGNORE_FULL then
                            if cel_a.image.width == spr.width and cel_a.image.height == spr.height then
                                skip_overlap = true
                            end
                            if cel_b.image.width == spr.width and cel_b.image.height == spr.height then
                                skip_overlap = true
                            end
                        end
                        if not skip_overlap then
                            local a_pos = cel_a.position
                            local b_pos = cel_b.position
                            local a_w = cel_a.image.width
                            local a_h = cel_a.image.height
                            local b_w = cel_b.image.width
                            local b_h = cel_b.image.height
                            local overlap = a_pos.x < b_pos.x + b_w
                                and a_pos.x + a_w > b_pos.x
                                and a_pos.y < b_pos.y + b_h
                                and a_pos.y + a_h > b_pos.y
                            if overlap then
                                analysis.overlaps = analysis.overlaps + 1
                                overlaps_total = overlaps_total + 1
                                if #overlaps < MAX_OVERLAPS_N then
                                    local entry = {
                                        frame = fi,
                                        a = layer_a.name,
                                        b = layer_b.name
                                    }
                                    if REPORT_BOUNDS then
                                        entry.a_bounds = { a_pos.x, a_pos.y, a_w, a_h }
                                        entry.b_bounds = { b_pos.x, b_pos.y, b_w, b_h }
                                    end
                                    table.insert(overlaps, entry)
                                else
                                    overlaps_truncated = true
                                end
                            end
                        end
                    end
                end
            end
        end
    end
end)

for _, layer in ipairs(target_layers) do
    if layer_activity[layer.name] == 0 then
        table.insert(analysis.inactive_layers, layer.name)
    end
end

if not REPORT_ONLY and changed then
    spr:saveAs(spr.filename)
end
local parts = {}
table.insert(parts, "{")
table.insert(parts, "\"frames\":{\"start\":" .. start_idx .. ",\"end\":" .. end_idx .. "},")
table.insert(parts, "\"reordered\":" .. tostring(sanitized.reordered) .. ",")
table.insert(parts, "\"ensured\":" .. sanitized.ensured .. ",")
table.insert(parts, "\"out_of_range\":" .. sanitized.out_of_range .. ",")
table.insert(parts, "\"opacity_set\":" .. sanitized.opacity_set .. ",")
table.insert(parts, "\"deleted\":" .. sanitized.deleted .. ",")
table.insert(parts, "\"analysis\":{")
table.insert(parts, "\"total_layers\":" .. analysis.total_layers .. ",")
table.insert(parts, "\"layers_checked\":" .. analysis.layers_checked .. ",")
table.insert(parts, "\"total_cels\":" .. analysis.total_cels .. ",")
table.insert(parts, "\"empty_frames\":" .. analysis.empty_frames .. ",")
table.insert(parts, "\"overlaps\":" .. analysis.overlaps .. ",")
table.insert(parts, "\"overlaps_total\":" .. overlaps_total .. ",")
table.insert(parts, "\"overlaps_truncated\":" .. tostring(overlaps_truncated) .. ",")
table.insert(parts, "\"inactive_layers\":[")
for i, name in ipairs(analysis.inactive_layers) do
    table.insert(parts, '\"' .. name .. '\"')
    if i < #analysis.inactive_layers then table.insert(parts, ",") end
end
table.insert(parts, "]")
table.insert(parts, "}")

if INCLUDE_STATS then
    table.insert(parts, ",\"layer_stats\":{")
    local count = 0
    for _, layer in ipairs(target_layers) do
        local stats = layer_stats[layer.name]
        if stats then
            count = count + 1
            table.insert(parts, '\"' .. layer.name .. '\":{')
            table.insert(parts, '\"frames_active\":' .. stats.frames_active .. ",")
            table.insert(parts, '\"cel_count\":' .. stats.cel_count .. ",")
            table.insert(parts, '\"full_canvas_cels\":' .. stats.full_canvas_cels .. ",")
            if stats.min_x == nil then
                table.insert(parts, '\"bounds\":null')
            else
                table.insert(parts, '\"bounds\":[' .. stats.min_x .. "," .. stats.min_y .. "," .. stats.max_x .. "," .. stats.max_y .. "]")
            end
            table.insert(parts, "}")
            if count < #target_layers then table.insert(parts, ",") end
        end
    end
    table.insert(parts, "}")
end

if analysis.empty_frames > 0 then
    table.insert(alerts, "empty_frames_detected")
end
if sanitized.out_of_range > 0 then
    table.insert(alerts, "cels_out_of_range")
end
for _, layer in ipairs(target_layers) do
    local stats = layer_stats[layer.name]
    if stats and stats.full_canvas_cels > 0 then
        table.insert(alerts, "full_canvas_cels:" .. layer.name)
    end
end
if #alerts > 0 then
    table.insert(parts, ",\"alerts\":[")
    for i, msg in ipairs(alerts) do
        table.insert(parts, '\"' .. msg .. '\"')
        if i < #alerts then table.insert(parts, ",") end
    end
    table.insert(parts, "]")
end

if #overlaps > 0 then
    table.insert(parts, ",\"overlap_samples\":[")
    for i, entry in ipairs(overlaps) do
        table.insert(parts, "{\"frame\":" .. entry.frame .. ",\"a\":\"" .. entry.a .. "\",\"b\":\"" .. entry.b .. "\"")
        if entry.a_bounds then
            table.insert(parts, ",\"a_bounds\":[" .. entry.a_bounds[1] .. "," .. entry.a_bounds[2] .. "," .. entry.a_bounds[3] .. "," .. entry.a_bounds[4] .. "]")
            table.insert(parts, ",\"b_bounds\":[" .. entry.b_bounds[1] .. "," .. entry.b_bounds[2] .. "," .. entry.b_bounds[3] .. "," .. entry.b_bounds[4] .. "]")
        end
        table.insert(parts, "}")
        if i < #overlaps then table.insert(parts, ",") end
    end
    table.insert(parts, "]")
end

table.insert(parts, "}")
local output = table.concat(parts)
print(output)
)LUA";

  return RunJsonScript(script, filename,
                       "Failed to sanitize animation: ");
}

// ---------------------------------------------------------------------------
// guide.py: animation_workflow_guide
// ---------------------------------------------------------------------------

ToolResult AnimationWorkflowGuide(const json11::Json& args) {
  std::string use_case = Trim(ArgString(args, "use_case", "character"));
  for (char& c : use_case)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  if (use_case.empty())
    use_case = "character";

  const char* bullets = nullptr;
  if (use_case == "character") {
    bullets = R"GUIDE(- List the key poses before drawing. A jump is crouch -> stretch on takeoff -> airborne -> squash on landing; an attack is windup -> strike -> follow-through. An attack is 4-6 frames, a jump 5-7, a walk 6-8.
- Draw each key pose on its own frame. copy_frame from the previous pose, erase_region the parts that move, then redraw them; never draw the new limb over the old one.
- On a big move the whole body takes part: weight shifts, torso leans or turns, head follows the torso. On small moves keep at least a 1 px bob or lean. Feet stay on the same ground line unless the character is airborne.
- Reuse the pixel boxes from the still: the head stays the same height and width in every frame. Check with render_onion_skin (scale 6), get_bounds (rise and fall frames should mirror) and compare_frames (layer_name/region to isolate a part): 0% means it did not change; a change box covering the whole sprite on a small move means it drifted.
- Add anticipation before big moves (lean back before a strike, crouch before a jump).
- Squash on impact, stretch on fast motion, and keep the overall volume about the same. Soft bodies (slimes, jelly) deform much more, 30-50% of their size, and change shape on every frame in the air, not only on takeoff and landing.
- For very fast moves, use one smear frame instead of in-betweens: the weapon or limb colors stretched along the arc, 1 frame only, 50-80 ms.
- Vary timing with set_frame_duration: 80-120 ms for normal frames, 150-250 ms for the anticipation hold, 50-80 ms for the strike.
- get_color_stats on each frame must report the same unique_colors count and the same colors. If one drifts, set_palette with your ramps and run quantize_to_palette.
- Outlines: one dark color is safest under 32 px. On larger sprites, selective outlining uses a darker outline where the body is in shadow and a lighter one where it is lit, but the outline must always be darker than the fill it borders and than the background.
- Idle and walk loops must close: the last frame flows into frame 1. Use set_tag direction pingpong for breathing.
- Use tween_cel_positions, offset_cel_positions or oscillate_cel_positions only for rigid objects and secondary motion (bobbing, breathing, hair, capes), never as the main animation.
- Tag the range with set_tag, then inspect it with view_sprite (frames="1-8"); an animated GIF cannot be inspected. Use export_animation (scale, background) or export_tag as GIF only for the final deliverable.
- Run audit_animation to catch missing cels and layer problems.
- Example, a 4-frame sword slash: 1) windup, body leans back with the sword behind the head, 180 ms; 2) strike, sword swept forward as a smear arc, 60 ms; 3) extension, arm and sword fully forward, torso turned, 100 ms; 4) recovery, sword low, weight settling, 120 ms.)GUIDE";
  } else if (use_case == "idle") {
    bullets = R"GUIDE(- An idle is a 2-6 frame breathing loop, never a pose held still: a fighter idles before and after every attack, and the attack starts from and returns to the idle pose.
- Stance: feet about shoulder width or narrower, knees almost straight. A wide stance with bent knees reads as dancing as soon as it bobs.
- Breath: torso, shoulders and head rise and fall 1 px together, on the same frame; the head moves with the shoulders. Only hair, cloth and capes lag one frame behind.
- When the hips drop 1 px, the knees soften forward by 1 px. The feet never move.
- Arms and a held weapon follow the shoulders by 1 px; the weapon tip may lag a frame, like cloth.
- Timing: 150-300 ms per frame. Close the loop: the last frame flows into frame 1 (set_tag direction pingpong suits a 2-3 frame breath).
- Check with compare_frames(layer_name=..., region=<feet>) that the feet do not change, and get_bounds that the top of the head moves 1 px at most.)GUIDE";
  } else if (use_case == "environment") {
    bullets = R"GUIDE(- Pick the palette first (apply_palette_preset or set_palette) so every layer shares it.
- Keep the background lower in contrast and saturation than the foreground, so characters read on top of it.
- Build the base scene once and copy it with copy_sprite for variants.
- Use propagate_cels for static layers (sky, mountains, ground).
- Animate only the moving layers (clouds, birds, water). Tweens and offsets suit these well.
- Loops must line up: the last frame should flow into the first. Check with render_onion_skin.
- Copy reusable assets across scenes with copy_layers_between_sprites.
- Tag loops and export GIFs to check pacing.
- Run audit_animation or animation_sanitize to validate layer coverage and overlaps.)GUIDE";
  } else {
    bullets = R"GUIDE(- Plan the key poses or states first, then draw each one on its own frame.
- Redraw what changes between key frames; move or tween cels only for rigid parts and secondary motion.
- Use layer-targeted tools (*_at) to avoid active-cel drift.
- Propagate static layers across the frame range.
- Vary frame durations: hold important frames longer.
- Use tags for loop ranges and export previews early.
- Run audit_animation or animation_sanitize to validate layer coverage and overlaps.)GUIDE";
  }

  return Ok(std::string("Animation Workflow Guide\nUse case: ") +
            use_case + "\n" + bullets);
}

}  // namespace

void RegisterViewAuditTools(ToolRegistry* registry) {
  registry->Add(
      "view_sprite",
      "Look at the sprite: renders its frames (nearest-neighbour scale, "
      "checkerboard, pixel grid, ruler tick marks) to a PNG file and "
      "returns JSON with the output path (this server is text-only, so "
      "the image is not returned inline).",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"frames", SchemaProp("string", "\"3\", \"1-4\" or \"1,3,6-8\"; '' = first 16")},
                  {"layer_name", SchemaProp("string", "Layer/group or '' for composite")},
                  {"scale", SchemaProp("integer", "Zoom 0 (auto) to 64")},
                  {"grid", SchemaProp("boolean", "Draw pixel grid (scale>=4)")},
                  {"rulers", SchemaProp("boolean", "Ruler margins/ticks")},
                  {"output_filename", SchemaProp("string", "PNG path; '' = temp file")},
                  {"region", SchemaProp("string", "\"x,y,w,h\" or ''")}},
                 {"filename"}),
      ViewSprite);

  registry->Add(
      "render_onion_skin",
      "Render a frame with neighboring frames as translucent "
      "onion-skin ghosts; saves a PNG and returns its path.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"frame_index", SchemaProp("integer", "1-based frame")},
                  {"output_filename", SchemaProp("string", "PNG path; '' = temp file")},
                  {"before", SchemaProp("integer", "Previous ghost frames")},
                  {"after", SchemaProp("integer", "Following ghost frames")},
                  {"scale", SchemaProp("integer", "Integer scale 1-64")},
                  {"ghost_opacity", SchemaProp("integer", "Ghost opacity 0-255")}},
                 {"filename", "frame_index"}),
      RenderOnionSkin);

  registry->Add(
      "set_onion_skin",
      "Configure onion skin settings (UI-only in batch mode: validates "
      "and reports, applies nothing).",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"enabled", SchemaProp("boolean", "Onion skin on/off")},
                  {"before", SchemaProp("integer", "Frames before")},
                  {"after", SchemaProp("integer", "Frames after")},
                  {"opacity", SchemaProp("integer", "Ghost opacity 0-255")}},
                 {"filename"}),
      SetOnionSkin);

  registry->Add(
      "audit_animation",
      "Audit animation frames for overlaps and out-of-range layer "
      "activity; returns JSON.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"start_frame", SchemaProp("integer", "First frame (1-based)")},
                  {"end_frame", SchemaProp("integer", "Last frame; omit for last")},
                  {"layer_names", SchemaProp("array", "Layers or null for all non-group")},
                  {"overlap_pairs", SchemaProp("array", "\"a,b\" or \"a:b\" pairs")},
                  {"layer_frame_ranges", SchemaProp("array", "\"layer:1-8,17-24\"")},
                  {"report_cels", SchemaProp("boolean", "Include per-frame cels")},
                  {"report_bounds", SchemaProp("boolean", "Include cel bounds")},
                  {"max_overlaps", SchemaProp("integer", "Overlap sample cap")},
                  {"max_out_of_range", SchemaProp("integer", "Out-of-range cap")}},
                 {"filename"}),
      AuditAnimation);

  registry->Add(
      "animation_sanitize",
      "Normalize animation consistency (reorder layers, ensure cels, "
      "fix out-of-range cels) and report overlaps/stats as JSON.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"start_frame", SchemaProp("integer", "First frame (1-based)")},
                  {"end_frame", SchemaProp("integer", "Last frame; omit for last")},
                  {"layer_names", SchemaProp("array", "Layers or null for all non-group")},
                  {"layer_order", SchemaProp("array", "Desired layer order")},
                  {"layer_frame_ranges", SchemaProp("array", "\"layer:1-8,17-24\"")},
                  {"ensure_layers", SchemaProp("array", "Layers needing cels")},
                  {"overlap_pairs", SchemaProp("array", "\"a,b\" or \"a:b\" pairs")},
                  {"report_bounds", SchemaProp("boolean", "Include cel bounds")},
                  {"max_overlaps", SchemaProp("integer", "Overlap sample cap")},
                  {"ignore_full_canvas_overlaps", SchemaProp("boolean", "Skip full-canvas cels")},
                  {"out_of_range_action", SchemaProp("string", "set_opacity_zero|delete_cels|none")},
                  {"out_of_range_opacity", SchemaProp("integer", "Opacity 0-255")},
                  {"report_only", SchemaProp("boolean", "Do not modify the sprite")},
                  {"include_stats", SchemaProp("boolean", "Include layer_stats")}},
                 {"filename"}),
      AnimationSanitize);

  registry->Add(
      "animation_workflow_guide",
      "Return a concise English guide for animating pixel art well "
      "(character, idle, environment or general).",
      MakeSchema({{"use_case", SchemaProp("string", "character|idle|environment|other")}},
                 {}),
      AnimationWorkflowGuide);
}

}  // namespace aseprite_mcp

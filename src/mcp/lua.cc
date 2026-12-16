// Aseprite MCP server (C++)
// Copyright (C) 2026  Igara Studio S.A.
//
// This program is distributed under the terms of
// the End-User License Agreement for Aseprite.

#include "src/mcp/lua.h"

#include <filesystem>

namespace aseprite_mcp {

std::string LuaEscape(const std::string& value) {
  std::string out;
  out.reserve(value.size());
  for (char ch : value) {
    switch (ch) {
      case '\\': out += "\\\\"; break;
      case '"': out += "\\\""; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\0': out += "\\0"; break;
      default: out += ch; break;
    }
  }
  return out;
}

std::string RejectTraversal(const std::string& path) {
  std::error_code ec;
  std::filesystem::path normalized =
      std::filesystem::weakly_canonical(path, ec);
  const std::filesystem::path& check = ec ? std::filesystem::path(path)
                                          : normalized;
  for (const auto& part : check)
    if (part == "..")
      return "Invalid filename: parent directory traversal not allowed";
  return {};
}

// Resolve a layer by name, searching inside groups (port of the
// reference Python implementation).
const char kFindLayerLua[] = R"LUA(
local function find_layer(spr, name)
    local queue = {}
    for _, layer in ipairs(spr.layers) do queue[#queue + 1] = layer end
    local head = 1
    while head <= #queue do
        local layer = queue[head]
        head = head + 1
        if layer.name == name then return layer end
        if layer.isGroup then
            for _, child in ipairs(layer.layers) do queue[#queue + 1] = child end
        end
    end
    if not string.find(name, "/", 1, true) then return nil end
    local segs = {}
    for segment in string.gmatch(name, "[^/]+") do segs[#segs + 1] = segment end
    local function resolve(layers, i)
        for j = #segs, i, -1 do
            local cand = table.concat(segs, "/", i, j)
            for _, layer in ipairs(layers) do
                if layer.name == cand then
                    if j == #segs then return layer end
                    if layer.isGroup then
                        local found = resolve(layer.layers, j + 1)
                        if found then return found end
                    end
                end
            end
        end
        return nil
    end
    return resolve(spr.layers, 1)
end
)LUA";

const char kIsolateLayerLua[] = R"LUA(
local function isolate_layer(layers, target)
    local found = false
    for _, layer in ipairs(layers) do
        if layer == target then
            layer.isVisible = true
            found = true
        elseif layer.isGroup and isolate_layer(layer.layers, target) then
            layer.isVisible = true
            found = true
        else
            layer.isVisible = false
        end
    end
    return found
end
)LUA";

const char kNormalizeCelLua[] = R"LUA(
local function normalize_cel(spr, layer, frame, create)
    local cel = layer:cel(frame)
    if not cel then
        if not create then return nil end
        local img = Image(spr.width, spr.height, spr.colorMode)
        return spr:newCel(layer, frame, img, Point(0, 0))
    end
    if cel.position.x == 0 and cel.position.y == 0
       and cel.image.width == spr.width and cel.image.height == spr.height then
        return cel
    end
    local img = Image(spr.width, spr.height, spr.colorMode)
    img:drawImage(cel.image, cel.position)
    cel.image = img
    cel.position = Point(0, 0)
    return cel
end
)LUA";

const char kPSetLua[] = R"LUA(
local function pset(img, x, y, color)
    if x >= 0 and y >= 0 and x < img.width and y < img.height then
        img:putPixel(x, y, color)
    end
end
)LUA";

// Render frame n of a flattened clone into a canvas-sized RGB image
// (port of the reference implementation's _FLATTEN_FRAME).
const char kFlattenFrameLua[] = R"LUA(
local function flatten_frame(clone, frame_idx, bg)
    local layer = clone.layers[#clone.layers]
    local img = Image(clone.width, clone.height, ColorMode.RGB)
    if bg then
        for py = 0, img.height - 1 do
            for px = 0, img.width - 1 do
                img:putPixel(px, py, bg)
            end
        end
    end
    local cel = layer:cel(clone.frames[frame_idx])
    if cel then
        img:drawImage(cel.image, cel.position)
    end
    return img
end
)LUA";

}  // namespace aseprite_mcp

// Aseprite MCP server (C++)
// Copyright (C) 2026  Igara Studio S.A.
//
// This program is distributed under the terms of
// the End-User License Agreement for Aseprite.

#include <cstdlib>
#include <string>
#include <vector>

#include "aseprite_process.h"
#include "json11.hpp"
#include "lua.h"
#include "src/mcp/tool_args.h"
#include "src/mcp/tool_registry.h"

namespace aseprite_mcp {
namespace {

// Strict #RRGGBB parse (alpha not allowed), matching the Python
// _parse_hex_color helper used by the tilemap tools.
bool ParseHexRgb(const std::string& value, int* r, int* g, int* b) {
  std::string h = value;
  if (!h.empty() && h.front() == '#')
    h.erase(h.begin());
  if (h.size() != 6)
    return false;
  auto nib = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  int vals[6];
  for (int i = 0; i < 6; ++i)
    vals[i] = nib(h[i]);
  for (int v : vals)
    if (v < 0)
      return false;
  *r = vals[0] * 16 + vals[1];
  *g = vals[2] * 16 + vals[3];
  *b = vals[4] * 16 + vals[5];
  return true;
}

// Field lookup on a JSON object; returns nullptr when absent or wrong type.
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

ToolResult CreateTilemapLayer(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int tile_width = ArgInt(args, "tile_width");
  int tile_height = ArgInt(args, "tile_height");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (tile_width <= 0 || tile_height <= 0)
    return Err("Tile dimensions must be > 0");

  std::string script = std::string(kFindLayerLua) +
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "-- Duplicate-name guard is top-level only: the new layer is created "
      "at the\n"
      "-- root, and Aseprite permits the same name inside a different "
      "group, so a\n"
      "-- recursive find_layer would reject valid names.\n"
      "local name_taken = false\n"
      "for _, layer in ipairs(spr.layers) do\n"
      "    if layer.name == \"" + LuaEscape(layer_name) +
      "\" then name_taken = true break end\n"
      "end\n"
      "if name_taken then print(\"ERROR:Layer with that name already "
      "exists\") return end\n"
      "\n"
      "app.transaction(function()\n"
      "    spr.gridBounds = Rectangle(0, 0, " +
      std::to_string(tile_width) + ", " + std::to_string(tile_height) +
      ")\n"
      "    app.command.NewLayer { tilemap = true }\n"
      "    app.activeLayer.name = \"" + LuaEscape(layer_name) + "\"\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Tilemap layer '" + layer_name + "' created with " +
                        std::to_string(tile_width) + "x" +
                        std::to_string(tile_height) + " tiles in " +
                        filename);
}

ToolResult DrawOnTile(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int tile_index = ArgInt(args, "tile_index");
  std::vector<json11::Json> pixels;
  if (args.is_object()) {
    auto it = args.object_items().find("pixels");
    if (it != args.object_items().end() && it->second.is_array())
      pixels = it->second.array_items();
  }
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (tile_index < 1)
    return Err("tile_index must be >= 1 (tile 0 is the reserved empty "
               "tile)");
  if (pixels.empty())
    return Err("Pixels list cannot be empty");

  std::string puts_lua;
  for (const auto& pixel : pixels) {
    std::string color = ObjString(pixel, "color");
    int r, g, b;
    if (!ParseHexRgb(color, &r, &g, &b))
      return Err("Invalid color value: " + color);
    int x = ObjInt(pixel, "x", 0);
    int y = ObjInt(pixel, "y", 0);
    puts_lua += "        put(img, " + std::to_string(x) + ", " +
                std::to_string(y) + ", app.pixelColor.rgba(" +
                std::to_string(r) + ", " + std::to_string(g) + ", " +
                std::to_string(b) + ", 255))\n";
  }

  std::string script = std::string(kFindLayerLua) +
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "local target = find_layer(spr, \"" + LuaEscape(layer_name) + "\")\n"
      "if not target then print(\"ERROR:Layer not found\") return end\n"
      "if not target.isTilemap then print(\"ERROR:Layer is not a tilemap "
      "layer\") return end\n"
      "\n"
      "local ts = target.tileset\n"
      "if not ts then print(\"ERROR:Layer has no tileset\") return end\n"
      "\n"
      "local idx = " + std::to_string(tile_index) + "\n"
      "if idx > #ts then print(\"ERROR:tile_index out of range (tileset "
      "has \" .. (#ts - 1) .. \" real tiles; pass \" .. #ts .. \" to "
      "append)\") return end\n"
      "\n"
      "app.transaction(function()\n"
      "    if idx == #ts then\n"
      "        spr:newTile(ts)\n"
      "    end\n"
      "    local tile = ts:tile(idx)\n"
      "    local img = tile.image:clone()\n"
      "    local function put(im, x, y, color)\n"
      "        if x >= 0 and y >= 0 and x < im.width and y < im.height "
      "then\n"
      "            im:putPixel(x, y, color)\n"
      "        end\n"
      "    end\n" +
      puts_lua +
      "    tile.image = img\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Drew " + std::to_string(pixels.size()) +
                        " pixels on tile " + std::to_string(tile_index) +
                        " of '" + layer_name + "' in " + filename);
}

ToolResult SetTiles(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index", 1);
  std::vector<json11::Json> tiles;
  if (args.is_object()) {
    auto it = args.object_items().find("tiles");
    if (it != args.object_items().end() && it->second.is_array())
      tiles = it->second.array_items();
  }
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (tiles.empty())
    return Err("Tiles list cannot be empty");

  std::string entries;
  for (const auto& t : tiles) {
    if (!entries.empty())
      entries += ", ";
    entries += "{" + std::to_string(ObjInt(t, "col")) + "," +
               std::to_string(ObjInt(t, "row")) + "," +
               std::to_string(ObjInt(t, "tile_index")) + "}";
  }

  std::string script = std::string(kFindLayerLua) +
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "local idx = " + std::to_string(frame_index) + "\n"
      "if idx < 1 or idx > #spr.frames then print(\"ERROR:Frame index "
      "out of range\") return end\n"
      "\n"
      "local target = find_layer(spr, \"" + LuaEscape(layer_name) + "\")\n"
      "if not target then print(\"ERROR:Layer not found\") return end\n"
      "if not target.isTilemap then print(\"ERROR:Layer is not a tilemap "
      "layer\") return end\n"
      "\n"
      "local ts = target.tileset\n"
      "local grid = spr.gridBounds\n"
      "local tw, th = grid.width, grid.height\n"
      "local cols = math.ceil(spr.width / tw)\n"
      "local rows = math.ceil(spr.height / th)\n"
      "\n"
      "local tiles = { " + entries + " }\n"
      "for _, t in ipairs(tiles) do\n"
      "    if t[1] < 0 or t[1] >= cols or t[2] < 0 or t[2] >= rows "
      "then\n"
      "        print(\"ERROR:Tile position (\" .. t[1] .. \",\" .. t[2] "
      ".. \") outside the \" .. cols .. \"x\" .. rows .. \" map\")\n"
      "        return\n"
      "    end\n"
      "    if t[3] < 0 or t[3] >= #ts then\n"
      "        print(\"ERROR:tile_index \" .. t[3] .. \" out of range "
      "(tileset has \" .. (#ts - 1) .. \" real tiles)\")\n"
      "        return\n"
      "    end\n"
      "end\n"
      "\n"
      "app.transaction(function()\n"
      "    local frame = spr.frames[idx]\n"
      "    local cel = target:cel(frame)\n"
      "    local img\n"
      "    if cel and cel.image.width == cols and cel.image.height == "
      "rows\n"
      "       and cel.position.x == 0 and cel.position.y == 0 then\n"
      "        img = cel.image\n"
      "    else\n"
      "        img = Image(cols, rows, ColorMode.TILEMAP)\n"
      "        if cel then\n"
      "            local old = cel.image\n"
      "            local ox = cel.position.x // tw\n"
      "            local oy = cel.position.y // th\n"
      "            for y = 0, old.height - 1 do\n"
      "                for x = 0, old.width - 1 do\n"
      "                    local nx, ny = x + ox, y + oy\n"
      "                    if nx >= 0 and ny >= 0 and nx < cols and ny < "
      "rows then\n"
      "                        img:putPixel(nx, ny, old:getPixel(x, y))\n"
      "                    end\n"
      "                end\n"
      "            end\n"
      "        end\n"
      "        cel = spr:newCel(target, frame, img, Point(0, 0))\n"
      "    end\n"
      "    for _, t in ipairs(tiles) do\n"
      "        img:putPixel(t[1], t[2], t[3])\n"
      "    end\n"
      "    cel.image = img\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Placed " + std::to_string(tiles.size()) +
                        " tiles on '" + layer_name + "' frame " +
                        std::to_string(frame_index) + " in " + filename);
}

ToolResult GetTileAt(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index", 1);
  int col = ArgInt(args, "col");
  int row = ArgInt(args, "row");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  std::string script = std::string(kFindLayerLua) +
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "local idx = " + std::to_string(frame_index) + "\n"
      "if idx < 1 or idx > #spr.frames then print(\"ERROR:Frame index "
      "out of range\") return end\n"
      "\n"
      "local target = find_layer(spr, \"" + LuaEscape(layer_name) + "\")\n"
      "if not target then print(\"ERROR:Layer not found\") return end\n"
      "if not target.isTilemap then print(\"ERROR:Layer is not a tilemap "
      "layer\") return end\n"
      "\n"
      "local grid = spr.gridBounds\n"
      "local cel = target:cel(spr.frames[idx])\n"
      "local tile = 0\n"
      "if cel then\n"
      "    local cx = " + std::to_string(col) +
      " - cel.position.x // grid.width\n"
      "    local cy = " + std::to_string(row) +
      " - cel.position.y // grid.height\n"
      "    if cx >= 0 and cy >= 0 and cx < cel.image.width and cy < "
      "cel.image.height then\n"
      "        tile = app.pixelColor.tileI(cel.image:getPixel(cx, cy))\n"
      "    end\n"
      "end\n"
      "print(\"TILE:\" .. tile)\n";

  ProcessResult r =
      AsepriteProcess::RunLuaScriptChecked(script, filename, 0);
  if (!r.success)
    return Err("Failed to read tile: " +
               (r.error.empty() ? r.output : r.error));

  for (const auto& line : SplitLines(r.output)) {
    if (line.rfind("TILE:", 0) == 0) {
      int tile_index = std::atoi(line.substr(5).c_str());
      json11::Json::object obj;
      obj["col"] = col;
      obj["row"] = row;
      obj["tile_index"] = tile_index;
      return ToolResult{false, json11::Json(obj).dump()};
    }
  }
  return Err("No tile data returned");
}

ToolResult GetTilemapInfo(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  std::string script = std::string(kFindLayerLua) +
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "local target = find_layer(spr, \"" + LuaEscape(layer_name) + "\")\n"
      "if not target then print(\"ERROR:Layer not found\") return end\n"
      "if not target.isTilemap then print(\"ERROR:Layer is not a tilemap "
      "layer\") return end\n"
      "\n"
      "local ts = target.tileset\n"
      "local grid = spr.gridBounds\n"
      "print(string.format(\"INFO:%d,%d,%d,%d,%d\",\n"
      "    grid.width, grid.height, #ts - 1,\n"
      "    math.ceil(spr.width / grid.width),\n"
      "    math.ceil(spr.height / grid.height)))\n";

  ProcessResult r =
      AsepriteProcess::RunLuaScriptChecked(script, filename, 0);
  if (!r.success)
    return Err("Failed to get tilemap info: " +
               (r.error.empty() ? r.output : r.error));

  for (const auto& line : SplitLines(r.output)) {
    if (line.rfind("INFO:", 0) != 0)
      continue;
    int vals[5] = {0, 0, 0, 0, 0};
    int count = 0;
    size_t pos = 5;
    while (count < 5 && pos <= line.size()) {
      size_t comma = line.find(',', pos);
      std::string part = line.substr(
          pos, comma == std::string::npos ? std::string::npos
                                          : comma - pos);
      vals[count++] = std::atoi(part.c_str());
      if (comma == std::string::npos)
        break;
      pos = comma + 1;
    }
    if (count < 5)
      continue;
    json11::Json::object obj;
    obj["tile_width"] = vals[0];
    obj["tile_height"] = vals[1];
    obj["tile_count"] = vals[2];
    obj["map_cols"] = vals[3];
    obj["map_rows"] = vals[4];
    return ToolResult{false, json11::Json(obj).dump()};
  }
  return Err("No tilemap data returned");
}

}  // namespace

void RegisterTilemapTools(ToolRegistry* registry) {
  registry->Add(
      "create_tilemap_layer",
      "Create a tilemap layer with its own tileset; sets the sprite grid "
      "to the tile size. Tile 0 is reserved for the empty tile.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "New tilemap layer")},
                  {"tile_width", SchemaProp("integer", "Tile width px")},
                  {"tile_height", SchemaProp("integer", "Tile height px")}},
                 {"filename", "layer_name", "tile_width", "tile_height"}),
      CreateTilemapLayer);

  registry->Add(
      "draw_on_tile",
      "Draw pixels onto a tile in a tilemap layer's tileset "
      "(tile-local coords; appends a new tile when tile_index == "
      "tile count).",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Tilemap layer")},
                  {"tile_index", SchemaProp("integer", "1-based tile index")},
                  {"pixels", SchemaProp("array",
                                        "[{x,y,color:#RRGGBB}]")}},
                 {"filename", "layer_name", "tile_index", "pixels"}),
      DrawOnTile);

  registry->Add(
      "set_tiles",
      "Place tiles on a tilemap layer by grid position "
      "(tile_index 0 clears the cell).",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Tilemap layer")},
                  {"frame_index", SchemaProp("integer", "1-based frame")},
                  {"tiles", SchemaProp("array",
                                       "[{col,row,tile_index}]")}},
                 {"filename", "layer_name", "frame_index", "tiles"}),
      SetTiles);

  registry->Add(
      "get_tile_at",
      "Read which tile is placed at a grid position (JSON "
      "{col,row,tile_index}; 0 = empty).",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Tilemap layer")},
                  {"frame_index", SchemaProp("integer", "1-based frame")},
                  {"col", SchemaProp("integer", "Grid column, 0-based")},
                  {"row", SchemaProp("integer", "Grid row, 0-based")}},
                 {"filename", "layer_name", "frame_index", "col", "row"}),
      GetTileAt);

  registry->Add(
      "get_tilemap_info",
      "Get tilemap layer info (tile size, tile count, map dimensions) "
      "as JSON.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Tilemap layer")}},
                 {"filename", "layer_name"}),
      GetTilemapInfo);
}

}  // namespace aseprite_mcp

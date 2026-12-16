// Aseprite MCP server (C++)
// Copyright (C) 2026  Igara Studio S.A.
//
// This program is distributed under the terms of
// the End-User License Agreement for Aseprite.

#include <string>

#include "json11.hpp"
#include "lua.h"
#include "src/mcp/tool_args.h"
#include "src/mcp/tool_registry.h"

namespace aseprite_mcp {
namespace {

const char kFindSliceLua[] = R"LUA(
local function find_slice(spr, name)
    for _, slice in ipairs(spr.slices) do
        if slice.name == name then return slice end
    end
    return nil
end
)LUA";

ToolResult CreateSlice(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string name = ArgString(args, "name");
  int x = ArgInt(args, "x");
  int y = ArgInt(args, "y");
  int width = ArgInt(args, "width");
  int height = ArgInt(args, "height");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (width <= 0 || height <= 0)
    return Err("Width and height must be > 0");
  if (name.empty())
    return Err("Slice name cannot be empty");

  std::string script = std::string(kFindSliceLua) +
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "if find_slice(spr, \"" + LuaEscape(name) +
      "\") then print(\"ERROR:Slice with that name already exists\") "
      "return end\n"
      "\n"
      "app.transaction(function()\n"
      "    local slice = spr:newSlice(Rectangle(" + std::to_string(x) +
      ", " + std::to_string(y) + ", " + std::to_string(width) + ", " +
      std::to_string(height) + "))\n"
      "    slice.name = \"" + LuaEscape(name) + "\"\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Slice '" + name + "' created at (" +
                        std::to_string(x) + "," + std::to_string(y) + ") " +
                        std::to_string(width) + "x" +
                        std::to_string(height) + " in " + filename);
}

ToolResult SetSliceCenter(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string name = ArgString(args, "name");
  int x = ArgInt(args, "x");
  int y = ArgInt(args, "y");
  int width = ArgInt(args, "width");
  int height = ArgInt(args, "height");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (width <= 0 || height <= 0)
    return Err("Width and height must be > 0");

  std::string script = std::string(kFindSliceLua) +
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "local slice = find_slice(spr, \"" + LuaEscape(name) + "\")\n"
      "if not slice then print(\"ERROR:Slice not found\") return end\n"
      "\n"
      "app.transaction(function()\n"
      "    slice.center = Rectangle(" + std::to_string(x) + ", " +
      std::to_string(y) + ", " + std::to_string(width) + ", " +
      std::to_string(height) + ")\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Slice '" + name +
                        "' 9-patch center set in " + filename);
}

ToolResult SetSlicePivot(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string name = ArgString(args, "name");
  int x = ArgInt(args, "x");
  int y = ArgInt(args, "y");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  std::string script = std::string(kFindSliceLua) +
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "local slice = find_slice(spr, \"" + LuaEscape(name) + "\")\n"
      "if not slice then print(\"ERROR:Slice not found\") return end\n"
      "\n"
      "app.transaction(function()\n"
      "    slice.pivot = Point(" + std::to_string(x) + ", " +
      std::to_string(y) + ")\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Slice '" + name + "' pivot set in " + filename);
}

ToolResult ListSlices(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  // One JSON object per slice printed as SLICE:{...} lines.
  std::string script = R"LUA(
local spr = app.activeSprite
if not spr then print("ERROR:No active sprite") return end

for _, slice in ipairs(spr.slices) do
    local b = slice.bounds
    local parts = {}
    parts[#parts + 1] = string.format('"name":%s', string.format("%q", slice.name))
    parts[#parts + 1] = string.format('"x":%d,"y":%d,"width":%d,"height":%d', b.x, b.y, b.width, b.height)
    if slice.center then
        local c = slice.center
        parts[#parts + 1] = string.format('"center":{"x":%d,"y":%d,"width":%d,"height":%d}', c.x, c.y, c.width, c.height)
    end
    if slice.pivot then
        parts[#parts + 1] = string.format('"pivot":{"x":%d,"y":%d}', slice.pivot.x, slice.pivot.y)
    end
    print("SLICE:{" .. table.concat(parts, ",") .. "}")
end
print("DONE")
)LUA";

  ProcessResult r =
      AsepriteProcess::RunLuaScriptChecked(script, filename, 0);
  if (!r.success)
    return Err("Failed to list slices: " +
               (r.error.empty() ? r.output : r.error));

  json11::Json::array slices;
  for (const auto& line : SplitLines(r.output)) {
    if (line.rfind("SLICE:", 0) != 0)
      continue;
    std::string err;
    json11::Json slice = json11::Json::parse(line.substr(6), err);
    if (err.empty())
      slices.push_back(slice);
  }
  return ToolResult{false, json11::Json(slices).dump()};
}

ToolResult DeleteSlice(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string name = ArgString(args, "name");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  std::string script = std::string(kFindSliceLua) +
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "local slice = find_slice(spr, \"" + LuaEscape(name) + "\")\n"
      "if not slice then print(\"ERROR:Slice not found\") return end\n"
      "\n"
      "app.transaction(function()\n"
      "    spr:deleteSlice(slice)\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Slice '" + name + "' deleted from " + filename);
}

}  // namespace

void RegisterSliceTools(ToolRegistry* registry) {
  registry->Add(
      "create_slice",
      "Create a named slice (rectangular region usable by game engines).",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"name", SchemaProp("string", "Slice name")},
                  {"x", SchemaProp("integer", "Left edge")},
                  {"y", SchemaProp("integer", "Top edge")},
                  {"width", SchemaProp("integer", "Slice width")},
                  {"height", SchemaProp("integer", "Slice height")}},
                 {"filename", "name", "x", "y", "width", "height"}),
      CreateSlice);

  registry->Add(
      "set_slice_center",
      "Set a slice's 9-patch stretchable center rectangle (relative to "
      "the slice origin).",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"name", SchemaProp("string", "Slice name")},
                  {"x", SchemaProp("integer", "Center left, slice-relative")},
                  {"y", SchemaProp("integer", "Center top, slice-relative")},
                  {"width", SchemaProp("integer", "Center width")},
                  {"height", SchemaProp("integer", "Center height")}},
                 {"filename", "name", "x", "y", "width", "height"}),
      SetSliceCenter);

  registry->Add(
      "set_slice_pivot",
      "Set a slice's pivot point (relative to the slice origin).",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"name", SchemaProp("string", "Slice name")},
                  {"x", SchemaProp("integer", "Pivot x, slice-relative")},
                  {"y", SchemaProp("integer", "Pivot y, slice-relative")}},
                 {"filename", "name", "x", "y"}),
      SetSlicePivot);

  registry->Add(
      "list_slices",
      "List all slices with bounds, 9-patch centers and pivots as JSON.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")}},
                 {"filename"}),
      ListSlices);

  registry->Add(
      "delete_slice",
      "Delete a slice by name.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"name", SchemaProp("string", "Slice name")}},
                 {"filename", "name"}),
      DeleteSlice);
}

}  // namespace aseprite_mcp

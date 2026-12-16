// Aseprite MCP server (C++)
// Copyright (C) 2026  Igara Studio S.A.
//
// This program is distributed under the terms of
// the End-User License Agreement for Aseprite.

#include <string>

#include "aseprite_process.h"
#include "json11.hpp"
#include "lua.h"
#include "src/mcp/tool_args.h"
#include "src/mcp/tool_registry.h"

namespace aseprite_mcp {

void RegisterSliceTools(ToolRegistry* registry);
void RegisterPixelTools(ToolRegistry* registry);
void RegisterExportTools(ToolRegistry* registry);
void RegisterDocumentTools(ToolRegistry* registry);
void RegisterFrameTools(ToolRegistry* registry);
void RegisterLayerCanvasTools(ToolRegistry* registry);
void RegisterRegionTools(ToolRegistry* registry);
void RegisterInspectTools(ToolRegistry* registry);
void RegisterTilemapTools(ToolRegistry* registry);
void RegisterExportExtraTools(ToolRegistry* registry);
void RegisterDrawTools(ToolRegistry* registry);
void RegisterSelectFxTools(ToolRegistry* registry);
void RegisterDrawExtraTools(ToolRegistry* registry);
void RegisterTextTools(ToolRegistry* registry);
void RegisterTweenTools(ToolRegistry* registry);
void RegisterViewAuditTools(ToolRegistry* registry);
void RegisterPreviewTools(ToolRegistry* registry);

void RegisterCoreTools(ToolRegistry* registry) {
  RegisterDocumentTools(registry);
  RegisterSliceTools(registry);
  RegisterPixelTools(registry);
  RegisterExportTools(registry);
  RegisterFrameTools(registry);
  RegisterLayerCanvasTools(registry);
  RegisterRegionTools(registry);
  RegisterInspectTools(registry);
  RegisterTilemapTools(registry);
  RegisterExportExtraTools(registry);
  RegisterDrawTools(registry);
  RegisterSelectFxTools(registry);
  RegisterDrawExtraTools(registry);
  RegisterTextTools(registry);
  RegisterTweenTools(registry);
  RegisterViewAuditTools(registry);
  RegisterPreviewTools(registry);
}

namespace {

ToolResult CreateCanvas(const json11::Json& args) {
  int width = ArgInt(args, "width");
  int height = ArgInt(args, "height");
  std::string filename = ArgString(args, "filename", "canvas.aseprite");
  if (width <= 0 || height <= 0)
    return Err("Width and height must be > 0");
  std::string trav = RejectTraversal(filename);
  if (!trav.empty())
    return Err(trav);

  std::string script =
      "local spr = Sprite(" + std::to_string(width) + ", " +
      std::to_string(height) + ")\n"
      "spr:saveAs(\"" + LuaEscape(filename) + "\")\n"
      "print(\"OK\")\n";

  ProcessResult r =
      AsepriteProcess::RunLuaScriptChecked(script, "", 0);
  if (!r.success)
    return Err("Failed to create canvas: " +
               (r.error.empty() ? r.output : r.error));
  return Ok("Canvas created successfully: " + filename);
}

ToolResult GetSpriteInfo(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  // The Lua script prints one JSON object; batch mode discards return
  // values so output MUST go through print().
  std::string script = R"LUA(
local spr = app.activeSprite
if not spr then print("ERROR:No active sprite") return end

local cm = "unknown"
if spr.colorMode == ColorMode.RGB then cm = "rgb"
elseif spr.colorMode == ColorMode.INDEXED then cm = "indexed"
elseif spr.colorMode == ColorMode.GRAY then cm = "gray" end

local parts = {}
table.insert(parts, "{")
table.insert(parts, "\"width\":" .. spr.width .. ",")
table.insert(parts, "\"height\":" .. spr.height .. ",")
table.insert(parts, "\"color_mode\":\"" .. cm .. "\",")
table.insert(parts, "\"frames\":" .. #spr.frames .. ",")
table.insert(parts, "\"durations_ms\":[")
for i, frame in ipairs(spr.frames) do
    table.insert(parts, tostring(math.floor(frame.duration * 1000 + 0.5)))
    if i < #spr.frames then table.insert(parts, ",") end
end
table.insert(parts, "],")
table.insert(parts, "\"layers\":[")
local first_layer = true
local function walk_layers(layers, parent)
    for _, layer in ipairs(layers) do
        if not first_layer then table.insert(parts, ",") end
        first_layer = false
        local pj = "null"
        if parent then pj = string.format("%q", parent) end
        local entry = "{\"name\":" .. string.format("%q", layer.name) .. ",\"visible\":" .. tostring(layer.isVisible) .. ",\"opacity\":" .. (layer.opacity or 255) .. ",\"is_group\":" .. tostring(layer.isGroup) .. ",\"parent\":" .. pj .. "}"
        table.insert(parts, entry)
        if layer.isGroup then walk_layers(layer.layers, layer.name) end
    end
end
walk_layers(spr.layers, nil)
table.insert(parts, "],")
local dirs = {[0]="forward", "reverse", "pingpong", "pingpong_reverse"}
table.insert(parts, "\"tags\":[")
for i, t in ipairs(spr.tags) do
    local entry = "{\"name\":" .. string.format("%q", t.name) .. ",\"from\":" .. t.fromFrame.frameNumber .. ",\"to\":" .. t.toFrame.frameNumber .. ",\"direction\":\"" .. (dirs[tonumber(t.aniDir)] or tostring(t.aniDir)) .. "\"}"
    table.insert(parts, entry)
    if i < #spr.tags then table.insert(parts, ",") end
end
table.insert(parts, "]}")
print(table.concat(parts))
)LUA";

  ProcessResult r =
      AsepriteProcess::RunLuaScriptChecked(script, filename, 0);
  if (!r.success)
    return Err("Failed to get sprite info: " +
               (r.error.empty() ? r.output : r.error));
  return ToolResult{false, r.output};
}

ToolResult AddLayer(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  std::string group = ArgString(args, "group");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (layer_name.empty())
    return Err("layer_name is required");

  std::string script = std::string(kFindLayerLua) +
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "local parent = nil\n"
      "if \"" + LuaEscape(group) + "\" ~= \"\" then\n"
      "    parent = find_layer(spr, \"" + LuaEscape(group) + "\")\n"
      "    if not parent then print(\"ERROR:Group not found\") return end\n"
      "    if not parent.isGroup then print(\"ERROR:Target is not a group\") return end\n"
      "end\n"
      "\n"
      "app.transaction(function()\n"
      "    local lyr = spr:newLayer()\n"
      "    lyr.name = \"" + LuaEscape(layer_name) + "\"\n"
      "    if parent then lyr.parent = parent end\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Layer '" + layer_name + "' added to " + filename);
}

ToolResult AddGroup(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string group_name = ArgString(args, "group_name");
  std::string parent_group = ArgString(args, "parent_group");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (group_name.empty())
    return Err("group_name is required");

  std::string script = std::string(kFindLayerLua) +
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "local parent = nil\n"
      "if \"" + LuaEscape(parent_group) + "\" ~= \"\" then\n"
      "    parent = find_layer(spr, \"" + LuaEscape(parent_group) + "\")\n"
      "    if not parent then print(\"ERROR:Parent group not found\") return end\n"
      "    if not parent.isGroup then print(\"ERROR:Target is not a group\") return end\n"
      "end\n"
      "\n"
      "app.transaction(function()\n"
      "    local grp = spr:newGroup()\n"
      "    grp.name = \"" + LuaEscape(group_name) + "\"\n"
      "    if parent then grp.parent = parent end\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Group '" + group_name + "' created in " + filename);
}

ToolResult AddFrame(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  std::string script = R"LUA(
local spr = app.activeSprite
if not spr then print("ERROR:No active sprite") return end

app.transaction(function()
    spr:newFrame()
end)

spr:saveAs(spr.filename)
print("OK")
)LUA";
  return RunChecked(script, filename,
                    "New frame added to " + filename);
}

ToolResult SetFrame(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  int frame_index = ArgInt(args, "frame_index", 1);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  std::string script =
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "local idx = " + std::to_string(frame_index) + "\n"
      "if idx < 1 or idx > #spr.frames then print(\"ERROR:Frame index out of range\") return end\n"
      "app.transaction(function() app.activeFrame = spr.frames[idx] end)\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";
  return RunChecked(script, filename,
                    "Active frame set to " + std::to_string(frame_index) +
                        " in " + filename);
}

ToolResult SetFrameDuration(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  int frame_index = ArgInt(args, "frame_index", 1);
  int duration_ms = ArgInt(args, "duration_ms");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (duration_ms <= 0)
    return Err("Duration must be > 0");

  std::string script =
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "local idx = " + std::to_string(frame_index) + "\n"
      "if idx < 1 or idx > #spr.frames then print(\"ERROR:Frame index out of range\") return end\n"
      "app.transaction(function() spr.frames[idx].duration = " +
      std::to_string(duration_ms) + " / 1000.0 end)\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";
  return RunChecked(script, filename,
                    "Frame " + std::to_string(frame_index) +
                        " duration set to " + std::to_string(duration_ms) +
                        "ms in " + filename);
}

ToolResult SetFrameDurationAll(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  int duration_ms = ArgInt(args, "duration_ms");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (duration_ms <= 0)
    return Err("Duration must be > 0");

  std::string script =
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "app.transaction(function()\n"
      "  for i = 1, #spr.frames do\n"
      "    spr.frames[i].duration = " + std::to_string(duration_ms) +
      " / 1000.0\n"
      "  end\n"
      "end)\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";
  return RunChecked(script, filename,
                    "Set duration of all frames to " +
                        std::to_string(duration_ms) + "ms in " + filename);
}

ToolResult SetTag(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string name = ArgString(args, "name");
  int from_frame = ArgInt(args, "from_frame", 1);
  int to_frame = ArgInt(args, "to_frame", 1);
  std::string direction = ArgString(args, "direction", "forward");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  static const std::pair<const char*, const char*> kDirs[] = {
      {"forward", "AniDir.FORWARD"},
      {"reverse", "AniDir.REVERSE"},
      {"pingpong", "AniDir.PING_PONG"},
      {"pingpong_reverse", "AniDir.PING_PONG_REVERSE"},
  };
  const char* ani_dir = nullptr;
  for (const auto& d : kDirs)
    if (direction == d.first)
      ani_dir = d.second;
  if (!ani_dir)
    return Err("Unsupported direction '" + direction +
               "' (forward, reverse, pingpong, pingpong_reverse)");

  std::string script =
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "local start_idx = " + std::to_string(from_frame) + "\n"
      "local end_idx = " + std::to_string(to_frame) + "\n"
      "if start_idx < 1 or end_idx > #spr.frames or start_idx > end_idx then\n"
      "    print(\"ERROR:Frame range out of bounds\") return\n"
      "end\n"
      "local tag = nil\n"
      "for _, t in ipairs(spr.tags) do\n"
      "    if t.name == \"" + LuaEscape(name) + "\" then tag = t break end\n"
      "end\n"
      "if not tag then\n"
      "    tag = spr:newTag(start_idx, end_idx)\n"
      "else\n"
      "    tag.fromFrame = spr.frames[start_idx]\n"
      "    tag.toFrame = spr.frames[end_idx]\n"
      "end\n"
      "tag.name = \"" + LuaEscape(name) + "\"\n"
      "tag.aniDir = " + ani_dir + "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";
  return RunChecked(script, filename,
                    "Tag '" + name + "' set to frames " +
                        std::to_string(from_frame) + "-" +
                        std::to_string(to_frame) +
                        " (direction=" + direction + ") in " + filename);
}

ToolResult DeleteTag(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string name = ArgString(args, "name");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  std::string script =
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "local target = nil\n"
      "for _, tag in ipairs(spr.tags) do\n"
      "    if tag.name == \"" + LuaEscape(name) + "\" then target = tag break end\n"
      "end\n"
      "if not target then print(\"ERROR:Tag not found\") return end\n"
      "app.transaction(function() spr:deleteTag(target) end)\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";
  return RunChecked(script, filename,
                    "Tag '" + name + "' deleted from " + filename);
}

ToolResult SetLayer(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  bool create = ArgBool(args, "create_if_missing");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  std::string script =
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      + std::string(kFindLayerLua) +
      "local target = find_layer(spr, \"" + LuaEscape(layer_name) + "\")\n"
      "app.transaction(function()\n"
      "    if not target then\n"
      "        if " + std::string(create ? "true" : "false") + " then\n"
      "            target = spr:newLayer()\n"
      "            target.name = \"" + LuaEscape(layer_name) + "\"\n"
      "        else\n"
      "            return\n"
      "        end\n"
      "    end\n"
      "    app.activeLayer = target\n"
      "end)\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";
  return RunChecked(script, filename,
                    "Active layer set to '" + layer_name + "' in " +
                        filename);
}

ToolResult SetLayerVisibility(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  bool visible = ArgBool(args, "visible", true);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  std::string script =
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      + std::string(kFindLayerLua) +
      "local target = find_layer(spr, \"" + LuaEscape(layer_name) + "\")\n"
      "if not target then print(\"ERROR:Layer not found\") return end\n"
      "app.transaction(function() target.isVisible = " +
      std::string(visible ? "true" : "false") + " end)\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";
  return RunChecked(script, filename,
                    "Layer '" + layer_name + "' visibility set in " +
                        filename);
}

ToolResult GetPalette(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  std::string script = R"LUA(
local spr = app.activeSprite
if not spr then print("ERROR:No active sprite") return end

local ok, pal = pcall(function() return spr.palettes[1] end)
if not ok or not pal then print("ERROR:No palette") return end

local parts = {}
local size = #pal
table.insert(parts, "[")
for i = 0, size - 1 do
    local c = pal:getColor(i)
    local hex = string.format("#%02X%02X%02X", c.red, c.green, c.blue)
    table.insert(parts, "\"" .. hex .. "\"")
    if i < size - 1 then table.insert(parts, ",") end
end
table.insert(parts, "]")
print(table.concat(parts))
)LUA";

  ProcessResult r =
      AsepriteProcess::RunLuaScriptChecked(script, filename, 0);
  if (!r.success)
    return Err("Failed to get palette: " +
               (r.error.empty() ? r.output : r.error));
  return ToolResult{false, r.output};
}

ToolResult SetPalette(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  std::vector<json11::Json> colors;
  if (args.is_object()) {
    auto it = args.object_items().find("colors");
    if (it != args.object_items().end() &&
        it->second.type() == json11::Json::ARRAY)
      colors = it->second.array_items();
  }
  if (colors.empty())
    return Err("colors list cannot be empty");

  std::string entries;
  for (size_t i = 0; i < colors.size(); ++i) {
    if (colors[i].type() != json11::Json::STRING)
      return Err("Colors must use #RRGGBB values");
    int r, g, b, a;
    if (!ParseHexColor(colors[i].string_value(), &r, &g, &b, &a))
      return Err("Colors must use #RRGGBB values");
    entries += "    pal:setColor(" + std::to_string(i) + ", Color(" +
               std::to_string(r) + ", " + std::to_string(g) + ", " +
               std::to_string(b) + "))\n";
  }

  std::string script =
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "local pal = Palette(" + std::to_string(colors.size()) + ")\n" +
      entries +
      "spr:setPalette(pal)\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";
  return RunChecked(script, filename,
                    "Palette set with " + std::to_string(colors.size()) +
                        " colors in " + filename);
}

ToolResult RunLuaScript(const json11::Json& args) {
  std::string script = ArgString(args, "script");
  std::string filename = ArgString(args, "filename");
  if (script.find_first_not_of(" \t\r\n") == std::string::npos)
    return Err("Script cannot be empty");
  if (!filename.empty() && !FileExists(filename))
    return Err("File " + filename + " not found");

  ProcessResult r =
      AsepriteProcess::RunLuaScript(script, filename, 0);
  if (!r.success)
    return Err("Script failed: " +
               (r.error.empty() ? r.output : r.error));
  std::string out = r.output;
  while (!out.empty() && (out.back() == '\n' || out.back() == '\r'))
    out.pop_back();
  return ToolResult{false, out.empty() ? "Script executed (no output printed)"
                                      : out};
}

}  // namespace

void RegisterDocumentTools(ToolRegistry* registry) {
  registry->Add(
      "create_canvas",
      "Create a new Aseprite canvas with the given dimensions.",
      MakeSchema({{"width", SchemaProp("integer", "Canvas width in pixels")},
                  {"height", SchemaProp("integer", "Canvas height in pixels")},
                  {"filename", SchemaProp("string", "Output .aseprite path")}},
                 {"width", "height"}),
      CreateCanvas);

  registry->Add(
      "get_sprite_info",
      "Return sprite metadata as JSON: size, color mode, frame durations, "
      "layers (with groups) and animation tags.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file to inspect")}},
                 {"filename"}),
      GetSpriteInfo);

  registry->Add(
      "add_layer",
      "Add a new layer, optionally inside a named group ('group/sub' path).",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "New layer name")},
                  {"group", SchemaProp("string", "Optional group name/path")}},
                 {"filename", "layer_name"}),
      AddLayer);

  registry->Add(
      "add_group",
      "Add a new (optionally nested) group layer.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"group_name", SchemaProp("string", "New group name")},
                  {"parent_group", SchemaProp("string", "Optional parent group")}},
                 {"filename", "group_name"}),
      AddGroup);

  registry->Add(
      "add_frame",
      "Append a new empty frame to the sprite.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")}},
                 {"filename"}),
      AddFrame);

  registry->Add(
      "set_frame",
      "Set the active frame by 1-based index.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"frame_index", SchemaProp("integer", "1-based frame index")}},
                 {"filename", "frame_index"}),
      SetFrame);

  registry->Add(
      "set_frame_duration",
      "Set one frame's duration in milliseconds.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"frame_index", SchemaProp("integer", "1-based frame index")},
                  {"duration_ms", SchemaProp("integer", "Duration in ms")}},
                 {"filename", "frame_index", "duration_ms"}),
      SetFrameDuration);

  registry->Add(
      "set_frame_duration_all",
      "Set every frame's duration in milliseconds.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"duration_ms", SchemaProp("integer", "Duration in ms")}},
                 {"filename", "duration_ms"}),
      SetFrameDurationAll);

  registry->Add(
      "set_tag",
      "Create or update an animation tag with a playback direction "
      "(forward, reverse, pingpong, pingpong_reverse).",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"name", SchemaProp("string", "Tag name")},
                  {"from_frame", SchemaProp("integer", "First frame (1-based)")},
                  {"to_frame", SchemaProp("integer", "Last frame (1-based)")},
                  {"direction", SchemaProp("string", "Playback direction")}},
                 {"filename", "name", "from_frame", "to_frame"}),
      SetTag);

  registry->Add(
      "delete_tag",
      "Delete an animation tag by name.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"name", SchemaProp("string", "Tag name")}},
                 {"filename", "name"}),
      DeleteTag);

  registry->Add(
      "set_layer",
      "Set the active layer by name, optionally creating it.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Layer name")},
                  {"create_if_missing", SchemaProp("boolean", "Create if absent")}},
                 {"filename", "layer_name"}),
      SetLayer);

  registry->Add(
      "set_layer_visibility",
      "Show or hide a layer by name.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Layer name")},
                  {"visible", SchemaProp("boolean", "Visibility flag")}},
                 {"filename", "layer_name"}),
      SetLayerVisibility);

  registry->Add(
      "get_palette",
      "Read the sprite palette as a JSON array of #RRGGBB colors.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")}},
                 {"filename"}),
      GetPalette);

  registry->Add(
      "set_palette",
      "Replace the sprite palette with a list of hex colors.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"colors", SchemaProp("array", "Hex colors (#RGB/#RRGGBB)")}},
                 {"filename", "colors"}),
      SetPalette);

  registry->Add(
      "run_lua_script",
      "Execute arbitrary Aseprite Lua in batch mode (last resort; runs "
      "unrestricted code on the host).",
      MakeSchema({{"script", SchemaProp("string", "Lua source code")},
                  {"filename", SchemaProp("string", "Optional file to open")}},
                 {"script"}),
      RunLuaScript);
}

}  // namespace aseprite_mcp

// Aseprite MCP server (C++)
// Copyright (C) 2026  Igara Studio S.A.
//
// This program is distributed under the terms of
// the End-User License Agreement for Aseprite.

#include <string>
#include <utility>

#include "json11.hpp"
#include "lua.h"
#include "src/mcp/tool_args.h"
#include "src/mcp/tool_registry.h"

namespace aseprite_mcp {
namespace {

std::string ToLowerAscii(std::string value) {
  for (char& ch : value) {
    if (ch >= 'A' && ch <= 'Z')
      ch = static_cast<char>(ch - 'A' + 'a');
  }
  return value;
}

ToolResult DeleteLayer(const json11::Json& args) {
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
      "if #spr.layers <= 1 then print(\"ERROR:Cannot delete the only layer\") return end\n"
      "\n"
      "app.transaction(function()\n"
      "    spr:deleteLayer(target)\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Layer '" + layer_name + "' deleted from " + filename);
}

ToolResult RenameLayer(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  std::string new_name = ArgString(args, "new_name");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (new_name.empty())
    return Err("New name cannot be empty");

  std::string script = std::string(kFindLayerLua) +
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "local target = find_layer(spr, \"" + LuaEscape(layer_name) + "\")\n"
      "if not target then print(\"ERROR:Layer not found\") return end\n"
      "\n"
      "app.transaction(function()\n"
      "    target.name = \"" + LuaEscape(new_name) + "\"\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Layer '" + layer_name + "' renamed to '" + new_name +
                        "' in " + filename);
}

ToolResult DuplicateLayer(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  std::string new_name = ArgString(args, "new_name");
  std::string group = ArgString(args, "group");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  std::string final_name = new_name.empty() ? layer_name + " copy" : new_name;

  std::string script = std::string(kFindLayerLua) +
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "local src = find_layer(spr, \"" + LuaEscape(layer_name) + "\")\n"
      "if not src then print(\"ERROR:Layer not found\") return end\n"
      "\n"
      "local parent = nil\n"
      "if \"" + LuaEscape(group) + "\" ~= \"\" then\n"
      "    parent = find_layer(spr, \"" + LuaEscape(group) + "\")\n"
      "    if not parent then print(\"ERROR:Group not found\") return end\n"
      "    if not parent.isGroup then print(\"ERROR:Target is not a group\") return end\n"
      "end\n"
      "\n"
      "app.transaction(function()\n"
      "    local copy = spr:newLayer()\n"
      "    copy.name = \"" + LuaEscape(final_name) + "\"\n"
      "    copy.opacity = src.opacity\n"
      "    copy.blendMode = src.blendMode\n"
      "    if parent then\n"
      "        copy.parent = parent\n"
      "    else\n"
      "        copy.stackIndex = src.stackIndex + 1\n"
      "    end\n"
      "    for _, frame in ipairs(spr.frames) do\n"
      "        local cel = src:cel(frame)\n"
      "        if cel then\n"
      "            local c = spr:newCel(copy, frame, cel.image:clone(), cel.position)\n"
      "            c.opacity = cel.opacity\n"
      "        end\n"
      "    end\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  std::string location =
      group.empty() ? "" : " inside group '" + group + "'";
  return RunChecked(script, filename,
                    "Layer '" + layer_name + "' duplicated as '" +
                        final_name + "'" + location + " in " + filename);
}

ToolResult ReorderLayer(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int position = ArgInt(args, "position");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (position < 1)
    return Err("Position must be >= 1");

  std::string script = std::string(kFindLayerLua) +
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "local target = find_layer(spr, \"" + LuaEscape(layer_name) + "\")\n"
      "if not target then print(\"ERROR:Layer not found\") return end\n"
      "if " + std::to_string(position) + " > #spr.layers then print(\"ERROR:Position out of range\") return end\n"
      "\n"
      "app.transaction(function()\n"
      "    target.stackIndex = " + std::to_string(position) + "\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Layer '" + layer_name + "' moved to position " +
                        std::to_string(position) + " in " + filename);
}

ToolResult SetLayerBlendMode(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  std::string mode = ToLowerAscii(ArgString(args, "mode"));
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  static const std::pair<const char*, const char*> kBlendModes[] = {
      {"normal", "BlendMode.NORMAL"},
      {"darken", "BlendMode.DARKEN"},
      {"multiply", "BlendMode.MULTIPLY"},
      {"color_burn", "BlendMode.COLOR_BURN"},
      {"lighten", "BlendMode.LIGHTEN"},
      {"screen", "BlendMode.SCREEN"},
      {"color_dodge", "BlendMode.COLOR_DODGE"},
      {"addition", "BlendMode.ADDITION"},
      {"overlay", "BlendMode.OVERLAY"},
      {"soft_light", "BlendMode.SOFT_LIGHT"},
      {"hard_light", "BlendMode.HARD_LIGHT"},
      {"difference", "BlendMode.DIFFERENCE"},
      {"exclusion", "BlendMode.EXCLUSION"},
      {"subtract", "BlendMode.SUBTRACT"},
      {"divide", "BlendMode.DIVIDE"},
      {"hue", "BlendMode.HSL_HUE"},
      {"saturation", "BlendMode.HSL_SATURATION"},
      {"color", "BlendMode.HSL_COLOR"},
      {"luminosity", "BlendMode.HSL_LUMINOSITY"},
  };
  const char* blend = nullptr;
  for (const auto& m : kBlendModes)
    if (mode == m.first)
      blend = m.second;
  if (!blend) {
    // Sorted list of valid modes for the error message.
    static const char* kSorted[] = {
        "addition", "color", "color_burn", "color_dodge", "darken",
        "difference", "divide", "exclusion", "hard_light", "hue",
        "lighten", "luminosity", "multiply", "normal", "overlay",
        "saturation", "screen", "soft_light", "subtract"};
    std::string valid;
    for (size_t i = 0; i < sizeof(kSorted) / sizeof(kSorted[0]); ++i) {
      if (i)
        valid += ", ";
      valid += kSorted[i];
    }
    return Err("Unknown blend mode '" + mode +
               "'. Valid modes: " + valid);
  }

  std::string script = std::string(kFindLayerLua) +
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "local target = find_layer(spr, \"" + LuaEscape(layer_name) + "\")\n"
      "if not target then print(\"ERROR:Layer not found\") return end\n"
      "\n"
      "app.transaction(function()\n"
      "    target.blendMode = " + std::string(blend) + "\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Layer '" + layer_name + "' blend mode set to " + mode +
                        " in " + filename);
}

ToolResult SetLayerOpacity(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int opacity = ArgInt(args, "opacity");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (opacity < 0 || opacity > 255)
    return Err("Opacity must be between 0 and 255");

  std::string script = std::string(kFindLayerLua) +
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "local target = find_layer(spr, \"" + LuaEscape(layer_name) + "\")\n"
      "if not target then print(\"ERROR:Layer not found\") return end\n"
      "\n"
      "app.transaction(function()\n"
      "    target.opacity = " + std::to_string(opacity) + "\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Layer '" + layer_name + "' opacity set to " +
                        std::to_string(opacity) + " in " + filename);
}

ToolResult MergeLayerDown(const json11::Json& args) {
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
      "if target.stackIndex <= 1 then print(\"ERROR:Layer is the bottom layer; nothing to merge into\") return end\n"
      "\n"
      "app.activeLayer = target\n"
      "app.command.MergeDownLayer()\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Layer '" + layer_name + "' merged down in " + filename);
}

ToolResult FlattenSprite(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  std::string script =
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "app.transaction(function()\n"
      "    spr:flatten()\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Sprite flattened in " + filename);
}

ToolResult CropCanvas(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  int x = ArgInt(args, "x");
  int y = ArgInt(args, "y");
  int width = ArgInt(args, "width");
  int height = ArgInt(args, "height");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (width <= 0 || height <= 0)
    return Err("Width and height must be > 0");

  std::string script =
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "if " + std::to_string(x) + " >= spr.width or " + std::to_string(y) +
      " >= spr.height or " + std::to_string(x) + " + " +
      std::to_string(width) + " <= 0 or " + std::to_string(y) + " + " +
      std::to_string(height) +
      " <= 0 then\n"
      "    print(\"ERROR:Crop rect is fully outside the canvas\") return\n"
      "end\n"
      "\n"
      "app.transaction(function()\n"
      "    spr:crop(" + std::to_string(x) + ", " + std::to_string(y) +
      ", " + std::to_string(width) + ", " + std::to_string(height) +
      ")\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Canvas cropped to (" + std::to_string(x) + "," +
                        std::to_string(y) + ") " + std::to_string(width) +
                        "x" + std::to_string(height) + " in " + filename);
}

ToolResult ResizeCanvas(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  int width = ArgInt(args, "width");
  int height = ArgInt(args, "height");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (width <= 0 || height <= 0)
    return Err("Width and height must be > 0");

  std::string script =
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "app.transaction(function()\n"
      "    spr:resize(" + std::to_string(width) + ", " +
      std::to_string(height) + ")\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Canvas resized to " + std::to_string(width) + "x" +
                        std::to_string(height) + " in " + filename);
}

ToolResult SetColorMode(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string mode = ToLowerAscii(ArgString(args, "mode"));
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (mode != "rgb" && mode != "grayscale" && mode != "indexed")
    return Err("mode must be 'rgb', 'grayscale', or 'indexed'");

  std::string script =
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "app.command.ChangePixelFormat { format = \"" + mode + "\" }\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Color mode set to " + mode + " in " + filename);
}

}  // namespace

void RegisterLayerCanvasTools(ToolRegistry* registry) {
  registry->Add(
      "delete_layer",
      "Delete a layer by name.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Layer to delete")}},
                 {"filename", "layer_name"}),
      DeleteLayer);

  registry->Add(
      "rename_layer",
      "Rename a layer.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Current layer name")},
                  {"new_name", SchemaProp("string", "New layer name")}},
                 {"filename", "layer_name", "new_name"}),
      RenameLayer);

  registry->Add(
      "duplicate_layer",
      "Duplicate a layer with all its cels across every frame, optionally "
      "inside a named group.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Layer to duplicate")},
                  {"new_name", SchemaProp("string", "Name for the copy")},
                  {"group", SchemaProp("string", "Optional target group")}},
                 {"filename", "layer_name"}),
      DuplicateLayer);

  registry->Add(
      "reorder_layer",
      "Move a layer to a new 1-based position in the layer stack.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Layer to move")},
                  {"position", SchemaProp("integer", "Target stack position")}},
                 {"filename", "layer_name", "position"}),
      ReorderLayer);

  registry->Add(
      "set_layer_blend_mode",
      "Set a layer's blend mode.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Layer to modify")},
                  {"mode", SchemaProp("string", "Blend mode name")}},
                 {"filename", "layer_name", "mode"}),
      SetLayerBlendMode);

  registry->Add(
      "set_layer_opacity",
      "Set a layer's opacity (0-255).",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Layer to modify")},
                  {"opacity", SchemaProp("integer", "Opacity 0-255")}},
                 {"filename", "layer_name", "opacity"}),
      SetLayerOpacity);

  registry->Add(
      "merge_layer_down",
      "Merge a layer into the layer directly below it.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Layer to merge down")}},
                 {"filename", "layer_name"}),
      MergeLayerDown);

  registry->Add(
      "flatten_sprite",
      "Flatten all layers into a single layer.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")}},
                 {"filename"}),
      FlattenSprite);

  registry->Add(
      "crop_canvas",
      "Crop the canvas to the given rectangle, discarding content outside "
      "it.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"x", SchemaProp("integer", "Crop left edge")},
                  {"y", SchemaProp("integer", "Crop top edge")},
                  {"width", SchemaProp("integer", "Crop width")},
                  {"height", SchemaProp("integer", "Crop height")}},
                 {"filename", "x", "y", "width", "height"}),
      CropCanvas);

  registry->Add(
      "resize_canvas",
      "Scale the canvas and all its content to new dimensions.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"width", SchemaProp("integer", "New canvas width")},
                  {"height", SchemaProp("integer", "New canvas height")}},
                 {"filename", "width", "height"}),
      ResizeCanvas);

  registry->Add(
      "set_color_mode",
      "Convert the sprite's color mode (rgb, grayscale, or indexed).",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"mode", SchemaProp("string", "rgb|grayscale|indexed")}},
                 {"filename", "mode"}),
      SetColorMode);
}

}  // namespace aseprite_mcp

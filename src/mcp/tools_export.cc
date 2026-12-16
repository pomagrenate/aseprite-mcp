// Aseprite MCP server (C++)
// Copyright (C) 2026  Igara Studio S.A.
//
// This program is distributed under the terms of
// the End-User License Agreement for Aseprite.

#include <filesystem>
#include <string>
#include <vector>

#include "aseprite_process.h"
#include "json11.hpp"
#include "lua.h"
#include "src/mcp/tool_args.h"
#include "src/mcp/tool_registry.h"

namespace aseprite_mcp {
namespace {

std::string ToLower(std::string s) {
  for (char& c : s)
    if (c >= 'A' && c <= 'Z')
      c = static_cast<char>(c - 'A' + 'a');
  return s;
}

std::string EnsureExtension(const std::string& path, const std::string& ext) {
  namespace fs = std::filesystem;
  fs::path p(path);
  if (ToLower(p.extension().string()) != "." + ext)
    return path + "." + ext;
  return path;
}

// Aseprite exits 0 even when it writes nothing (or, for multi-frame
// sprites saved to a still format, frame-numbered siblings like
// out1.png). Confirms a file matching `path` or `stem*ext` exists.
bool ProducedFileExists(const std::string& path) {
  namespace fs = std::filesystem;
  std::error_code ec;
  if (fs::exists(path, ec))
    return true;

  fs::path p(path);
  std::string stem = p.stem().string();
  std::string ext = ToLower(p.extension().string());
  fs::path dir = p.has_parent_path() ? p.parent_path() : fs::path(".");
  if (!fs::exists(dir, ec))
    return false;
  for (const auto& entry : fs::directory_iterator(dir, ec)) {
    if (!entry.is_regular_file())
      continue;
    std::string name = entry.path().filename().string();
    if (ToLower(entry.path().extension().string()) == ext &&
        name.size() >= stem.size() &&
        name.compare(0, stem.size(), stem) == 0)
      return true;
  }
  return false;
}

// Finds the first produced sibling (stem*ext) and returns its path.
std::string FindProducedFile(const std::string& path) {
  namespace fs = std::filesystem;
  std::error_code ec;
  if (fs::exists(path, ec))
    return path;
  fs::path p(path);
  std::string stem = p.stem().string();
  std::string ext = ToLower(p.extension().string());
  fs::path dir = p.has_parent_path() ? p.parent_path() : fs::path(".");
  std::string best;
  for (const auto& entry : fs::directory_iterator(dir, ec)) {
    if (!entry.is_regular_file())
      continue;
    std::string name = entry.path().filename().string();
    if (ToLower(entry.path().extension().string()) == ext &&
        name.size() >= stem.size() &&
        name.compare(0, stem.size(), stem) == 0 &&
        (best.empty() || name < best))
      best = name;
  }
  if (best.empty())
    return {};
  return (dir / best).string();
}

ToolResult ExportSprite(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string output = ArgString(args, "output_filename");
  std::string format = ToLower(ArgString(args, "format", "png"));
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (output.empty())
    return Err("output_filename is required");
  std::string trav = RejectTraversal(output);
  if (!trav.empty())
    return Err(trav);
  output = EnsureExtension(output, format);

  ProcessResult r = AsepriteProcess::Run(
      {"--batch", filename, "--save-as", output}, 0);
  if (r.success && !ProducedFileExists(output)) {
    r.success = false;
    r.error =
        "Aseprite exited 0 but wrote no file (the format may not be "
        "writable via --save-as)";
  }
  if (!r.success)
    return Err("Failed to export sprite: " +
               (r.error.empty() ? r.output : r.error));
  return Ok("Sprite exported successfully to " + output);
}

ToolResult CopySprite(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string output = ArgString(args, "output_filename");
  bool overwrite = ArgBool(args, "overwrite");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  output = EnsureExtension(output, "aseprite");
  std::string trav = RejectTraversal(output);
  if (!trav.empty())
    return Err(trav);
  if (FileExists(output) && !overwrite)
    return Err("Output file " + output + " already exists");

  std::string script =
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "spr:saveAs(\"" + LuaEscape(output) + "\")\n"
      "print(\"OK\")\n";
  ProcessResult r =
      AsepriteProcess::RunLuaScriptChecked(script, filename, 0);
  if (r.success && !FileExists(output)) {
    r.success = false;
    r.error = "Aseprite exited 0 but wrote no file";
  }
  if (!r.success)
    return Err("Failed to copy sprite: " +
               (r.error.empty() ? r.output : r.error));
  return Ok("Sprite copied to " + output);
}

ToolResult ExportFrame(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  int frame_index = ArgInt(args, "frame_index", 1);
  std::string output = ArgString(args, "output_filename");
  int scale = ArgInt(args, "scale", 1);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (scale < 1 || scale > 64)
    return Err("scale must be between 1 and 64");
  std::string trav = RejectTraversal(output);
  if (!trav.empty())
    return Err(trav);
  output = EnsureExtension(output, "png");

  int f0 = frame_index - 1;  // --frame-range is 0-based
  std::vector<std::string> cmd = {
      "--batch", filename, "--frame-range",
      std::to_string(f0) + "," + std::to_string(f0),
      "--scale", std::to_string(scale), "--save-as", output};
  ProcessResult r = AsepriteProcess::Run(cmd, 0);
  if (!r.success)
    return Err("Failed to export frame: " +
               (r.error.empty() ? r.output : r.error));

  if (!FileExists(output)) {
    std::string produced = FindProducedFile(output);
    if (produced.empty())
      return Err("Export reported success but " + output +
                 " was not created");
    std::error_code ec;
    std::filesystem::rename(produced, output, ec);
    if (ec)
      return Err("Exported " + produced + " but could not rename to " +
                 output);
  }
  return Ok("Frame " + std::to_string(frame_index) + " exported to " +
            output + " at " + std::to_string(scale) + "x");
}

// Resolves a tag name to a 0-based "from,to" frame range via Lua.
// Returns false and fills error on failure.
bool ResolveTagRange(const std::string& filename,
                     const std::string& tag_name,
                     std::string* range,
                     std::string* error) {
  std::string script =
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "for _, tag in ipairs(spr.tags) do\n"
      "    if tag.name == \"" + LuaEscape(tag_name) + "\" then\n"
      "        print(\"RANGE:\" .. (tag.fromFrame.frameNumber - 1) .. \",\" .. (tag.toFrame.frameNumber - 1))\n"
      "        return\n"
      "    end\n"
      "end\n"
      "print(\"ERROR:Tag not found\")\n";

  ProcessResult r =
      AsepriteProcess::RunLuaScriptChecked(script, filename, 0);
  if (!r.success) {
    *error = r.error.empty() ? r.output : r.error;
    return false;
  }
  for (const auto& line : SplitLines(r.output)) {
    if (line.rfind("RANGE:", 0) == 0) {
      *range = line.substr(6);
      return true;
    }
  }
  *error = "no range returned";
  return false;
}

ToolResult ExportSpriteSheet(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string output = ArgString(args, "output_filename");
  std::string sheet_type = ArgString(args, "sheet_type", "horizontal");
  std::string data_filename = ArgString(args, "data_filename");
  int scale = ArgInt(args, "scale", 1);
  int padding = ArgInt(args, "padding", 0);
  std::string tag_name = ArgString(args, "tag_name");
  std::string data_format = ArgString(args, "data_format", "json-array");
  bool list_tags = ArgBool(args, "list_tags");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  static const char* kTypes[] = {"horizontal", "vertical", "rows",
                                 "columns", "packed"};
  bool type_ok = false;
  for (const char* t : kTypes)
    if (sheet_type == t)
      type_ok = true;
  if (!type_ok)
    return Err("sheet_type must be one of: horizontal, vertical, rows, "
               "columns, packed");
  if (scale < 1 || scale > 64)
    return Err("scale must be between 1 and 64");
  if (padding < 0)
    return Err("padding must be >= 0");
  if (data_format != "json-array" && data_format != "json-hash")
    return Err("data_format must be 'json-array' or 'json-hash'");
  std::string trav = RejectTraversal(output);
  if (!trav.empty())
    return Err(trav);
  output = EnsureExtension(output, "png");

  // Frame filters only apply to --sheet when they appear before the
  // input file; resolve the tag to a 0-based --frame-range.
  std::vector<std::string> cmd = {"--batch"};
  if (!tag_name.empty()) {
    std::string range, error;
    if (!ResolveTagRange(filename, tag_name, &range, &error))
      return Err("Failed to resolve tag: " + error);
    cmd.push_back("--frame-range");
    cmd.push_back(range);
  }
  cmd.push_back(filename);
  if (scale > 1) {
    cmd.push_back("--scale");
    cmd.push_back(std::to_string(scale));
  }
  cmd.push_back("--sheet-type");
  cmd.push_back(sheet_type);
  if (padding > 0) {
    cmd.push_back("--shape-padding");
    cmd.push_back(std::to_string(padding));
  }
  if (!data_filename.empty()) {
    std::string dtrav = RejectTraversal(data_filename);
    if (!dtrav.empty())
      return Err(dtrav);
    cmd.push_back("--data");
    cmd.push_back(data_filename);
    cmd.push_back("--format");
    cmd.push_back(data_format);
    if (list_tags)
      cmd.push_back("--list-tags");
  }
  cmd.push_back("--sheet");
  cmd.push_back(output);

  ProcessResult r = AsepriteProcess::Run(cmd, 0);
  if (r.success && !ProducedFileExists(output)) {
    r.success = false;
    r.error = "Aseprite exited 0 but wrote no sheet file";
  }
  if (r.success && !data_filename.empty() && !FileExists(data_filename)) {
    r.success = false;
    r.error = "Aseprite exited 0 but wrote no data file";
  }
  if (!r.success)
    return Err("Failed to export sprite sheet: " +
               (r.error.empty() ? r.output : r.error));
  std::string msg = "Sprite sheet exported to " + output + " (" +
                    sheet_type + ")";
  if (!data_filename.empty())
    msg += " with data file " + data_filename;
  return Ok(msg);
}

ToolResult ExportTag(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string tag_name = ArgString(args, "tag_name");
  std::string output = ArgString(args, "output_filename");
  int scale = ArgInt(args, "scale", 1);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (scale < 1 || scale > 64)
    return Err("scale must be between 1 and 64");
  std::string trav = RejectTraversal(output);
  if (!trav.empty())
    return Err(trav);

  // --tag silently exports *all* frames when the tag does not exist,
  // so validate the tag up front.
  {
    std::string script =
        "local spr = app.activeSprite\n"
        "if not spr then print(\"ERROR:No active sprite\") return end\n"
        "for _, tag in ipairs(spr.tags) do\n"
        "    if tag.name == \"" + LuaEscape(tag_name) + "\" then print(\"OK\") return end\n"
        "end\n"
        "print(\"ERROR:Tag not found\")\n";
    ProcessResult check =
        AsepriteProcess::RunLuaScriptChecked(script, filename, 0);
    if (!check.success)
      return Err("Failed to export tag: " +
                 (check.error.empty() ? check.output : check.error));
  }

  std::vector<std::string> cmd = {"--batch", filename, "--tag", tag_name};
  if (scale > 1) {
    cmd.push_back("--scale");
    cmd.push_back(std::to_string(scale));
  }
  cmd.push_back("--save-as");
  cmd.push_back(output);

  ProcessResult r = AsepriteProcess::Run(cmd, 0);
  if (r.success && !ProducedFileExists(output)) {
    r.success = false;
    r.error = "Aseprite exited 0 but wrote no file";
  }
  if (!r.success)
    return Err("Failed to export tag: " +
               (r.error.empty() ? r.output : r.error));
  return Ok("Tag '" + tag_name + "' exported to " + output);
}

ToolResult ExportAnimation(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string output = ArgString(args, "output_filename");
  std::string tag = ArgString(args, "tag");
  int scale = ArgInt(args, "scale", 1);
  std::string background = ArgString(args, "background");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (scale < 1 || scale > 64)
    return Err("scale must be between 1 and 64");
  std::string trav = RejectTraversal(output);
  if (!trav.empty())
    return Err(trav);
  std::string ext = ToLower(std::filesystem::path(output).extension().string());
  if (ext != ".gif" && ext != ".png")
    return Err("output_filename must end in .gif or .png");

  int br = 0, bg = 0, bb = 0, ba = 0;
  bool has_bg = false;
  if (!background.empty()) {
    if (!ParseHexColor(background, &br, &bg, &bb, &ba))
      return Err("Invalid color value: " + background);
    has_bg = true;
  }

  std::string source = filename;
  namespace fs = std::filesystem;
  std::error_code ec;
  fs::path tmp_dir =
      fs::temp_directory_path(ec) / "aseprite_mcp_export";
  fs::create_directories(tmp_dir, ec);
  fs::path copy_path = tmp_dir / "export.aseprite";

  if (!tag.empty() || has_bg) {
    // --tag silently exports every frame when the tag is missing, so
    // check it first; build the background copy in the same run.
    std::string safe_copy = LuaEscape(copy_path.generic_string());
    std::string script =
        "local spr = app.activeSprite\n"
        "if not spr then print(\"ERROR:No active sprite\") return end\n"
        "local tag = \"" + LuaEscape(tag) + "\"\n"
        "if tag ~= \"\" then\n"
        "    local found = false\n"
        "    for _, t in ipairs(spr.tags) do\n"
        "        if t.name == tag then found = true end\n"
        "    end\n"
        "    if not found then print(\"ERROR:Tag not found\") return end\n"
        "end\n"
        "if " + std::string(has_bg ? "true" : "false") + " then\n"
        "    local copy = Sprite(spr)\n"
        "    app.activeSprite = copy\n"
        "    if copy.colorMode ~= ColorMode.RGB then\n"
        "        app.command.ChangePixelFormat{ ui=false, format=\"rgb\" }\n"
        "    end\n"
        "    local layer = copy:newLayer()\n"
        "    layer.name = \"export background\"\n"
        "    layer.stackIndex = 1\n"
        "    local color = Color(" + std::to_string(br) + ", " +
        std::to_string(bg) + ", " + std::to_string(bb) + ", " +
        std::to_string(ba) + ")\n"
        "    for _, frame in ipairs(copy.frames) do\n"
        "        local img = Image(copy.width, copy.height, ColorMode.RGB)\n"
        "        img:clear(color)\n"
        "        copy:newCel(layer, frame, img, Point(0, 0))\n"
        "    end\n"
        "    copy:saveAs(\"" + safe_copy + "\")\n"
        "end\n"
        "print(\"OK\")\n";
    ProcessResult check =
        AsepriteProcess::RunLuaScriptChecked(script, filename, 0);
    if (!check.success)
      return Err("Failed to export animation: " +
                 (check.error.empty() ? check.output : check.error));
    if (has_bg)
      source = copy_path.generic_string();
  }

  std::vector<std::string> cmd = {"--batch", source};
  if (!tag.empty()) {
    cmd.push_back("--tag");
    cmd.push_back(tag);
  }
  if (scale > 1) {
    cmd.push_back("--scale");
    cmd.push_back(std::to_string(scale));
  }
  cmd.push_back("--save-as");
  cmd.push_back(output);

  ProcessResult r = AsepriteProcess::Run(cmd, 0);
  fs::remove(copy_path, ec);
  fs::remove(tmp_dir, ec);

  if (r.success && !ProducedFileExists(output)) {
    r.success = false;
    r.error = "Aseprite exited 0 but wrote no file";
  }
  if (!r.success)
    return Err("Failed to export animation: " +
               (r.error.empty() ? r.output : r.error));
  std::string what = tag.empty() ? "Animation" : "Tag '" + tag + "'";
  std::string msg = what + " exported to " + output + " at " +
                    std::to_string(scale) + "x";
  if (has_bg)
    msg += " on " + background;
  return Ok(msg);
}

}  // namespace

void RegisterExportTools(ToolRegistry* registry) {
  registry->Add(
      "export_sprite",
      "Export the Aseprite file to another format (png, gif, jpg, ...).",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"output_filename", SchemaProp("string", "Output path")},
                  {"format", SchemaProp("string", "Output format")}},
                 {"filename", "output_filename"}),
      ExportSprite);

  registry->Add(
      "copy_sprite",
      "Copy a sprite to a new .aseprite file.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"output_filename", SchemaProp("string", "Output .aseprite")},
                  {"overwrite", SchemaProp("boolean", "Overwrite existing")}},
                 {"filename", "output_filename"}),
      CopySprite);

  registry->Add(
      "export_frame",
      "Export a single frame as a PNG, optionally scaled up.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"frame_index", SchemaProp("integer", "1-based frame")},
                  {"output_filename", SchemaProp("string", "Output PNG")},
                  {"scale", SchemaProp("integer", "Integer scale 1-64")}},
                 {"filename", "frame_index", "output_filename"}),
      ExportFrame);

  registry->Add(
      "export_spritesheet",
      "Export frames as a sprite sheet (horizontal/vertical/rows/columns/"
      "packed) with optional JSON metadata and per-tag filtering.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"output_filename", SchemaProp("string", "Sheet PNG path")},
                  {"sheet_type", SchemaProp("string", "Layout type")},
                  {"data_filename", SchemaProp("string", "JSON metadata path")},
                  {"scale", SchemaProp("integer", "Scale factor")},
                  {"padding", SchemaProp("integer", "Padding px")},
                  {"tag_name", SchemaProp("string", "Only this tag's frames")},
                  {"data_format", SchemaProp("string", "json-array|json-hash")},
                  {"list_tags", SchemaProp("boolean", "Include tag metadata")}},
                 {"filename", "output_filename"}),
      ExportSpriteSheet);

  registry->Add(
      "export_tag",
      "Export the frames of an animation tag as a GIF or PNG sequence.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"tag_name", SchemaProp("string", "Tag to export")},
                  {"output_filename", SchemaProp("string", "Output path")},
                  {"scale", SchemaProp("integer", "Scale factor")}},
                 {"filename", "tag_name", "output_filename"}),
      ExportTag);

  registry->Add(
      "export_animation",
      "Export the animation for sharing: GIF or PNG sequence, scaled, "
      "optionally on a background colour (sprite itself unchanged).",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"output_filename", SchemaProp("string", ".gif or .png")},
                  {"tag", SchemaProp("string", "Tag or '' for all frames")},
                  {"scale", SchemaProp("integer", "Scale 1-64")},
                  {"background", SchemaProp("string", "Hex bg colour")}},
                 {"filename", "output_filename"}),
      ExportAnimation);
}

}  // namespace aseprite_mcp

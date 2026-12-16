// Aseprite MCP server (C++)
// Copyright (C) 2026  Igara Studio S.A.
//
// This program is distributed under the terms of
// the End-User License Agreement for Aseprite.

#include <string>
#include <vector>

#include "aseprite_process.h"
#include "json11.hpp"
#include "lua.h"
#include "src/mcp/tool_args.h"
#include "src/mcp/tool_registry.h"

namespace aseprite_mcp {
namespace {

// Lua block that guarantees an active cel exists inside an
// app.transaction: falls back to layer 1 / frame 1 when there is none.
// Port of the repeated preamble in tools/drawing.py.
const char kEnsureActiveCelLua[] =
    "        local cel = app.activeCel\n"
    "        if not cel then\n"
    "            app.activeLayer = spr.layers[1]\n"
    "            app.activeFrame = spr.frames[1]\n"
    "            cel = app.activeCel\n"
    "            if not cel then\n"
    "                print(\"ERROR:No active cel and couldn't create one\") "
    "return\n"
    "            end\n"
    "        end\n";

// Script trailer shared by the drawing tools: close the transaction,
// save and report success.
const char kSaveAndOkLua[] =
    "    end)\n"
    "\n"
    "    spr:saveAs(spr.filename)\n"
    "    print(\"OK\")\n";

// Runs a generated drawing script and maps the outcome to a ToolResult,
// mirroring the Python "success -> '<what> successfully in <file>'"
// message shape.
ToolResult RunDrawScript(const std::string& script,
                         const std::string& filename,
                         const std::string& what,
                         const std::string& fail_prefix) {
  ProcessResult r =
      AsepriteProcess::RunLuaScriptChecked(script, filename, 0);
  if (!r.success)
    return Err(fail_prefix + ": " +
               (r.error.empty() ? r.output : r.error));
  return Ok(what + " successfully in " + filename);
}

// Parses "#RRGGBB" / "#RRGGBBAA" via ParseHexColor. Returns false and
// sets *message on invalid input.
bool ParseDrawColor(const std::string& value, int* r, int* g, int* b,
                    int* a, std::string* message) {
  if (!ParseHexColor(value, r, g, b, a)) {
    *message = "Invalid color value: " + value;
    return false;
  }
  return true;
}

ToolResult DrawPixels(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  // Collect and validate the pixel list up front so a bad colour does
  // not leave a half-built script.
  struct Pixel {
    int x, y, r, g, b, a;
  };
  std::vector<Pixel> pixels;
  if (args.is_object()) {
    auto it = args.object_items().find("pixels");
    if (it != args.object_items().end() &&
        it->second.type() == json11::Json::ARRAY) {
      for (const auto& item : it->second.array_items()) {
        if (item.type() != json11::Json::OBJECT)
          continue;
        int r = 0, g = 0, b = 0, a = 255;
        std::string color = ArgString(item, "color", "#000000");
        std::string msg;
        if (!ParseDrawColor(color, &r, &g, &b, &a, &msg))
          return Err(msg);
        pixels.push_back(Pixel{ArgInt(item, "x", 0),
                               ArgInt(item, "y", 0), r, g, b, a});
      }
    }
  }
  if (pixels.empty())
    return Err("pixels must be a non-empty array of {x, y, color}");

  // Coordinates are sprite-global; img:putPixel is cel-local, so the
  // generated lines offset by cel.position like the Python version.
  std::string pixel_lines;
  for (const Pixel& p : pixels) {
    pixel_lines += "        img:putPixel(" + std::to_string(p.x) +
                   " - cox, " + std::to_string(p.y) + " - coy, Color(" +
                   std::to_string(p.r) + ", " + std::to_string(p.g) +
                   ", " + std::to_string(p.b) + ", " +
                   std::to_string(p.a) + "))\n";
  }

  std::string script =
      "    local spr = app.activeSprite\n"
      "    if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "    app.transaction(function()\n" +
      std::string(kEnsureActiveCelLua) +
      "        local img = cel.image\n"
      "        local cox = cel.position.x\n"
      "        local coy = cel.position.y\n" +
      pixel_lines + std::string(kSaveAndOkLua);

  return RunDrawScript(script, filename, "Pixels drawn", "Failed to draw pixels");
}

ToolResult DrawLine(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  int x1 = ArgInt(args, "x1");
  int y1 = ArgInt(args, "y1");
  int x2 = ArgInt(args, "x2");
  int y2 = ArgInt(args, "y2");
  std::string color = ArgString(args, "color", "#000000");
  int thickness = ArgInt(args, "thickness", 1);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  int r, g, b, a;
  std::string msg;
  if (!ParseDrawColor(color, &r, &g, &b, &a, &msg))
    return Err(msg);

  // Bresenham with an optional square brush; arguments are translated
  // into cel-local space before calling the Lua helpers, matching the
  // Python implementation.
  std::string script =
      "    local spr = app.activeSprite\n"
      "    if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "    local function put_thick(img, x, y, color, size)\n"
      "        local r = math.max(0, math.floor(size / 2))\n"
      "        for oy = -r, r do\n"
      "            for ox = -r, r do\n"
      "                img:putPixel(x + ox, y + oy, color)\n"
      "            end\n"
      "        end\n"
      "    end\n"
      "\n"
      "    local function draw_line(img, x0, y0, x1, y1, color, size)\n"
      "        local dx = math.abs(x1 - x0)\n"
      "        local sx = x0 < x1 and 1 or -1\n"
      "        local dy = -math.abs(y1 - y0)\n"
      "        local sy = y0 < y1 and 1 or -1\n"
      "        local err = dx + dy\n"
      "        while true do\n"
      "            if size > 1 then\n"
      "                put_thick(img, x0, y0, color, size)\n"
      "            else\n"
      "                img:putPixel(x0, y0, color)\n"
      "            end\n"
      "            if x0 == x1 and y0 == y1 then break end\n"
      "            local e2 = 2 * err\n"
      "            if e2 >= dy then err = err + dy; x0 = x0 + sx end\n"
      "            if e2 <= dx then err = err + dx; y0 = y0 + sy end\n"
      "        end\n"
      "    end\n"
      "\n"
      "    app.transaction(function()\n" +
      std::string(kEnsureActiveCelLua) +
      "        local img = cel.image\n"
      "        local cox = cel.position.x\n"
      "        local coy = cel.position.y\n"
      "        local color = Color(" + std::to_string(r) + ", " +
      std::to_string(g) + ", " + std::to_string(b) + ", " +
      std::to_string(a) + ")\n"
      "        draw_line(img, " + std::to_string(x1) + " - cox, " +
      std::to_string(y1) + " - coy, " + std::to_string(x2) +
      " - cox, " + std::to_string(y2) +
      " - coy, color, " + std::to_string(thickness) + ")\n" +
      std::string(kSaveAndOkLua);

  return RunDrawScript(script, filename, "Line drawn", "Failed to draw line");
}

// Shared body for the app.useTool-based drawing tools (rectangle, fill,
// circle). |tool_expr| is a Lua expression evaluating to the tool name
// string; |points_lua| is the body of the points table.
ToolResult RunToolDraw(const json11::Json& args,
                       const std::string& tool_lua,
                       const std::string& points_lua,
                       const std::string& color_arg,
                       const std::string& what,
                       const std::string& fail_prefix,
                       const std::string& extra_check_error = "") {
  std::string filename = ArgString(args, "filename");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (!extra_check_error.empty())
    return Err(extra_check_error);

  std::string color = ArgString(args, color_arg.c_str(), "#000000");
  int r, g, b, a;
  std::string msg;
  if (!ParseDrawColor(color, &r, &g, &b, &a, &msg))
    return Err(msg);

  std::string script =
      "    local spr = app.activeSprite\n"
      "    if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "    app.transaction(function()\n" +
      std::string(kEnsureActiveCelLua) +
      "        local color = Color(" + std::to_string(r) + ", " +
      std::to_string(g) + ", " + std::to_string(b) + ", " +
      std::to_string(a) + ")\n"
      "        app.useTool({\n"
      "            tool=" + tool_lua + ",\n"
      "            color=color,\n"
      "            points={" + points_lua + "}\n"
      "        })\n" +
      std::string(kSaveAndOkLua);

  return RunDrawScript(script, filename, what, fail_prefix);
}

ToolResult DrawRectangle(const json11::Json& args) {
  int x = ArgInt(args, "x");
  int y = ArgInt(args, "y");
  int width = ArgInt(args, "width");
  int height = ArgInt(args, "height");
  bool fill = ArgBool(args, "fill", false);

  // app.useTool treats both points as inclusive corners, so the second
  // point sits at (x+width-1, y+height-1) for a width x height rect.
  int x2 = x + width - 1;
  int y2 = y + height - 1;
  std::string points = "Point(" + std::to_string(x) + ", " +
                       std::to_string(y) + "), Point(" +
                       std::to_string(x2) + ", " + std::to_string(y2) + ")";
  std::string tool = fill ? "\"filled_rectangle\"" : "\"rectangle\"";
  return RunToolDraw(args, tool, points, "color", "Rectangle drawn",
                     "Failed to draw rectangle",
                     width <= 0 || height <= 0
                         ? "Width and height must be > 0"
                         : "");
}

ToolResult FillArea(const json11::Json& args) {
  int x = ArgInt(args, "x");
  int y = ArgInt(args, "y");
  std::string points = "Point(" + std::to_string(x) + ", " +
                       std::to_string(y) + ")";
  return RunToolDraw(args, "\"paint_bucket\"", points, "color",
                     "Area filled", "Failed to fill area");
}

ToolResult DrawCircle(const json11::Json& args) {
  int center_x = ArgInt(args, "center_x");
  int center_y = ArgInt(args, "center_y");
  int radius = ArgInt(args, "radius");
  bool fill = ArgBool(args, "fill", false);
  int x0 = center_x - radius;
  int y0 = center_y - radius;
  int x1 = center_x + radius;
  int y1 = center_y + radius;
  std::string points = "Point(" + std::to_string(x0) + ", " +
                       std::to_string(y0) + "), Point(" +
                       std::to_string(x1) + ", " + std::to_string(y1) + ")";
  std::string tool = fill ? "\"filled_ellipse\"" : "\"ellipse\"";
  return RunToolDraw(args, tool, points, "color", "Circle drawn",
                     "Failed to draw circle");
}

}  // namespace

void RegisterDrawTools(ToolRegistry* registry) {
  registry->Add(
      "draw_pixels",
      "Draw individual pixels on the active layer/frame, each with its "
      "own colour.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"pixels", SchemaProp(
                               "array",
                               "Pixel objects: {x, y, color '#RRGGBB[A]'}")}},
                 {"filename", "pixels"}),
      DrawPixels);

  registry->Add(
      "draw_line",
      "Draw a line on the active layer/frame (Bresenham, optional "
      "thickness).",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"x1", SchemaProp("integer", "Start x")},
                  {"y1", SchemaProp("integer", "Start y")},
                  {"x2", SchemaProp("integer", "End x")},
                  {"y2", SchemaProp("integer", "End y")},
                  {"color", SchemaProp("string", "Hex colour")},
                  {"thickness", SchemaProp("integer", "Line thickness")}},
                 {"filename", "x1", "y1", "x2", "y2"}),
      DrawLine);

  registry->Add(
      "draw_rectangle",
      "Draw a rectangle outline or filled rectangle on the active "
      "layer/frame.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"x", SchemaProp("integer", "Top-left x")},
                  {"y", SchemaProp("integer", "Top-left y")},
                  {"width", SchemaProp("integer", "Width in pixels")},
                  {"height", SchemaProp("integer", "Height in pixels")},
                  {"color", SchemaProp("string", "Hex colour")},
                  {"fill", SchemaProp("boolean", "Fill the rectangle")}},
                 {"filename", "x", "y", "width", "height"}),
      DrawRectangle);

  registry->Add(
      "fill_area",
      "Flood-fill an area from a point using the paint bucket tool.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"x", SchemaProp("integer", "Fill origin x")},
                  {"y", SchemaProp("integer", "Fill origin y")},
                  {"color", SchemaProp("string", "Hex colour")}},
                 {"filename", "x", "y"}),
      FillArea);

  registry->Add(
      "draw_circle",
      "Draw a circle outline or filled circle centred on a point.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"center_x", SchemaProp("integer", "Centre x")},
                  {"center_y", SchemaProp("integer", "Centre y")},
                  {"radius", SchemaProp("integer", "Radius in pixels")},
                  {"color", SchemaProp("string", "Hex colour")},
                  {"fill", SchemaProp("boolean", "Fill the circle")}},
                 {"filename", "center_x", "center_y", "radius"}),
      DrawCircle);
}

}  // namespace aseprite_mcp

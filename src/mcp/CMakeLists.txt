# Aseprite MCP server (C++)
# Copyright (C) 2026  Igara Studio S.A.
#
# This program is distributed under the terms of
# the End-User License Agreement for Aseprite.

add_executable(aseprite-mcp
  aseprite_process.cc
  json_rpc.cc
  lua.cc
  main.cc
  mcp_server.cc
  tool_registry.cc
  tools_document.cc
  tools_draw.cc
  tools_draw_extra.cc
  tools_export.cc
  tools_export_extra.cc
  tools_frames.cc
  tools_inspect.cc
  tools_layers_canvas.cc
  tools_pixels.cc
  tools_regions.cc
  tools_select_fx.cc
  tools_slices.cc
  tools_text.cc
  tools_tilemap.cc
  tools_tween.cc
  tools_view_audit.cc
  tools_preview.cc)

target_include_directories(aseprite-mcp PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(aseprite-mcp PRIVATE json11)
if(WIN32)
  target_link_libraries(aseprite-mcp PRIVATE ws2_32 gdi32 user32)
endif()
target_compile_features(aseprite-mcp PRIVATE cxx_std_20)

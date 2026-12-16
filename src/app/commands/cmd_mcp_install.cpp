// Aseprite
// Copyright (C) 2026  Igara Studio S.A.
//
// This program is distributed under the terms of
// the End-User License Agreement for Aseprite.

#ifdef HAVE_CONFIG_H
  #include "config.h"
#endif

#include "app/commands/command.h"
#include "app/context.h"
#include "app/i18n/strings.h"
#include "app/mcp/installer.h"
#include "app/ui/main_window.h"
#include "base/fs.h"
#include "fmt/format.h"
#include "mcp_install.xml.h"
#include "ui/alert.h"

namespace app {

using namespace ui;

namespace {

// Server name used in the devin-cli configuration. Kept distinct from
// the Python-based "aseprite" server so both can coexist while the C++
// port is being evaluated.
constexpr const char kMcpServerName[] = "aseprite-cpp";

}  // namespace

class McpInstallCommand : public Command {
public:
  McpInstallCommand();

protected:
  bool onEnabled(Context* context) override;
  void onExecute(Context* context) override;
};

McpInstallCommand::McpInstallCommand() : Command(CommandId::McpInstall())
{
}

bool McpInstallCommand::onEnabled(Context* context)
{
  return context->isUIAvailable();
}

void McpInstallCommand::onExecute(Context* context)
{
  const std::string exe_path = FindAsepriteMcpExecutable();
  const std::string project_dir = base::get_current_path();

  gen::McpInstall window;
  window.serverPath()->setText(exe_path.empty()
                                   ? "(aseprite-mcp not found — build the "
                                     "'aseprite-mcp' target first)"
                                   : exe_path);
  window.projectDir()->setText(project_dir);
  window.scopeProject()->setSelected(true);

  window.install()->Click.connect([&window, exe_path, project_dir] {
    const McpInstallScope scope =
        window.scopeUser()->isSelected() ? McpInstallScope::kUser
                                         : McpInstallScope::kProjectLocal;
    window.status()->setText("Installing...");

    const McpInstallResult result =
        InstallDevinMcpServer(scope, project_dir, kMcpServerName, exe_path);

    window.status()->setText(result.message.empty()
                                 ? result.error
                                 : result.message);

    AlertPtr alert(new Alert);
    alert->setTitle(result.success ? "MCP Install" : "MCP Install Failed");
    alert->addLabel(result.success ? result.message.c_str()
                                   : ("Failed: " + result.error).c_str(),
                    CENTER);
    alert->addButton(Strings::general_ok());
    alert->show();
  });

  window.openWindowInForeground();
}

Command* CommandFactory::createMcpInstallCommand()
{
  return new McpInstallCommand;
}

}  // namespace app

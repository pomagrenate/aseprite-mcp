// Aseprite MCP server (C++)
// Copyright (C) 2026  Igara Studio S.A.
//
// This program is distributed under the terms of
// the End-User License Agreement for Aseprite.

// Port of aseprite_mcp/tools/preview.py: the Python version spawns a
// detached `python -m http.server --directory <dir>` child per port.
// Inside the persistent aseprite-mcp.exe stdio process we cannot rely
// on a child we can taskkill, so each preview server is a detached
// std::thread running a minimal HTTP/1.1 static file server (Winsock).
// Routes mirror http.server: GET/HEAD of any path serves the file
// under the root directory, directories get a simple listing (or
// index.html), everything else is 404/403.

#include <algorithm>
#include <atomic>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "json11.hpp"
#include "src/mcp/tool_args.h"
#include "src/mcp/tool_registry.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

namespace aseprite_mcp {
namespace {

#ifdef _WIN32

// ---- Preview server state ------------------------------------------------

struct PreviewServer {
  int port = 0;
  std::string directory;
  std::atomic<bool> stop{false};
  SOCKET listen_socket = INVALID_SOCKET;
  std::thread thread;
};

std::mutex g_servers_mutex;
std::map<int, std::shared_ptr<PreviewServer>> g_servers;
std::once_flag g_wsa_once;

void EnsureWsa() {
  std::call_once(g_wsa_once, [] {
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    // Intentionally no WSACleanup: the process owns the sockets for
    // its whole lifetime and the OS reclaims them on exit.
  });
}

// ---- Small helpers -------------------------------------------------------

std::string HtmlEscape(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) {
    switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      default: out += c;
    }
  }
  return out;
}

// Percent-decodes a URL path component sequence (%XX -> byte).
// '+' is left literal (correct for path segments).
std::string UrlDecode(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size()) {
      auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
      };
      int hi = hex(s[i + 1]), lo = hex(s[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out += static_cast<char>(hi * 16 + lo);
        i += 2;
        continue;
      }
    }
    out += s[i];
  }
  return out;
}

bool SendAll(SOCKET sock, const char* data, size_t len) {
  size_t sent = 0;
  while (sent < len) {
    int n = send(sock, data + sent, static_cast<int>(len - sent), 0);
    if (n <= 0)
      return false;
    sent += static_cast<size_t>(n);
  }
  return true;
}

bool SendAll(SOCKET sock, const std::string& data) {
  return SendAll(sock, data.data(), data.size());
}

std::string ContentTypeFor(const std::string& path) {
  std::string ext = std::filesystem::path(path).extension().string();
  std::transform(ext.begin(), ext.end(), ext.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  static const std::map<std::string, std::string> kTypes = {
      {".html", "text/html; charset=utf-8"},
      {".htm",  "text/html; charset=utf-8"},
      {".css",  "text/css; charset=utf-8"},
      {".js",   "application/javascript; charset=utf-8"},
      {".json", "application/json"},
      {".png",  "image/png"},
      {".jpg",  "image/jpeg"},
      {".jpeg", "image/jpeg"},
      {".gif",  "image/gif"},
      {".webp", "image/webp"},
      {".svg",  "image/svg+xml"},
      {".ico",  "image/x-icon"},
      {".bmp",  "image/bmp"},
      {".txt",  "text/plain; charset=utf-8"},
      {".aseprite", "application/octet-stream"},
      {".ase",  "application/octet-stream"},
  };
  auto it = kTypes.find(ext);
  return it == kTypes.end() ? "application/octet-stream" : it->second;
}

std::string HttpHead(int code,
                     const std::string& reason,
                     const std::string& content_type,
                     size_t content_length) {
  std::ostringstream out;
  out << "HTTP/1.1 " << code << " " << reason << "\r\n"
      << "Content-Type: " << content_type << "\r\n"
      << "Content-Length: " << content_length << "\r\n"
      << "Connection: close\r\n"
      << "\r\n";
  return out.str();
}

bool SendError(SOCKET sock, int code, const std::string& reason,
               const std::string& message) {
  std::string body = "<html><head><title>" + std::to_string(code) + " " +
                     reason + "</title></head><body><h1>" +
                     std::to_string(code) + " " + reason +
                     "</h1><p>" + HtmlEscape(message) + "</p></body></html>";
  return SendAll(sock, HttpHead(code, reason,
                                "text/html; charset=utf-8", body.size())) &&
         SendAll(sock, body);
}

// Reads the HTTP request head (up to the blank line). Returns false on
// timeout/error/oversized request.
bool ReadRequestHead(SOCKET sock, std::string* head) {
  head->clear();
  char buf[4096];
  while (head->size() < 16384) {
    size_t marker = head->find("\r\n\r\n");
    if (marker != std::string::npos) {
      head->resize(marker + 4);
      return true;
    }
    int n = recv(sock, buf, sizeof(buf), 0);
    if (n <= 0)
      return false;
    head->append(buf, static_cast<size_t>(n));
  }
  return false;
}

// Resolves a URL path to a filesystem path under root. Rejects
// traversal ("..", absolute paths, drive letters). Returns false on
// violation; sets is_dir.
bool ResolvePath(const std::string& root,
                 const std::string& url_path,
                 std::string* resolved,
                 bool* is_dir) {
  namespace fs = std::filesystem;
  // Strip leading slashes and split into components manually so
  // ".." segments are caught before the OS ever sees them.
  std::string decoded = UrlDecode(url_path);
  std::string norm = decoded;
  for (char& c : norm)
    if (c == '\\')
      c = '/';
  std::vector<std::string> parts;
  std::stringstream ss(norm);
  std::string part;
  while (std::getline(ss, part, '/')) {
    if (part.empty() || part == ".")
      continue;
    if (part == "..")
      return false;
    parts.push_back(part);
  }

  fs::path target = fs::path(root);
  for (const std::string& p : parts)
    target /= p;

  std::error_code ec;
  target = fs::weakly_canonical(target, ec);
  if (ec)
    return false;

  fs::path canon_root = fs::weakly_canonical(root, ec);
  if (ec)
    return false;
  std::string t = target.generic_string();
  std::string r = canon_root.generic_string();
  if (!r.empty() && r.back() != '/')
    r += '/';
  if (t != canon_root.generic_string() &&
      t.compare(0, r.size(), r) != 0)
    return false;  // escaped the root

  if (fs::is_directory(target, ec)) {
    *is_dir = true;
    *resolved = target.generic_string();
    return true;
  }
  if (fs::is_regular_file(target, ec)) {
    *is_dir = false;
    *resolved = target.generic_string();
    return true;
  }
  return false;
}

// Percent-encodes characters unsafe in a URL path segment.
std::string UrlEncodePath(const std::string& s) {
  std::ostringstream out;
  for (unsigned char c : s) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
        c == '~')
      out << static_cast<char>(c);
    else
      out << '%' << std::uppercase << std::hex << std::setw(2)
          << std::setfill('0') << static_cast<int>(c) << std::dec
          << std::nouppercase;
  }
  return out.str();
}

std::string DirectoryListing(const std::string& fs_path,
                             const std::string& url_path) {
  namespace fs = std::filesystem;
  std::ostringstream out;
  out << "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
      << "<title>Directory listing for " << HtmlEscape(url_path)
      << "</title></head><body><h1>Directory listing for "
      << HtmlEscape(url_path) << "</h1><hr><ul>";
  if (url_path != "/") {
    // Link back to the parent directory.
    std::string parent = url_path;
    while (parent.size() > 1 && parent.back() == '/')
      parent.pop_back();
    size_t slash = parent.find_last_of('/');
    parent = slash == std::string::npos ? "/" : parent.substr(0, slash + 1);
    out << "<li><a href=\"" << HtmlEscape(parent) << "\">../</a></li>";
  }
  std::vector<fs::path> dirs, files;
  std::error_code ec;
  for (const auto& entry : fs::directory_iterator(fs_path, ec)) {
    if (entry.is_directory(ec))
      dirs.push_back(entry.path().filename());
    else if (entry.is_regular_file(ec))
      files.push_back(entry.path().filename());
  }
  auto by_name = [](const fs::path& a, const fs::path& b) {
    return a.generic_string() < b.generic_string();
  };
  std::sort(dirs.begin(), dirs.end(), by_name);
  std::sort(files.begin(), files.end(), by_name);
  for (const auto& d : dirs)
    out << "<li><a href=\"" << HtmlEscape(UrlEncodePath(d.generic_string()))
        << "/\">" << HtmlEscape(d.generic_string()) << "/</a></li>";
  for (const auto& f : files)
    out << "<li><a href=\"" << HtmlEscape(UrlEncodePath(f.generic_string()))
        << "\">" << HtmlEscape(f.generic_string()) << "</a></li>";
  out << "</ul><hr></body></html>";
  return out.str();
}

void HandleClient(SOCKET client, const std::string& directory) {
  // Bound how long a stalled client can hold the single-threaded loop.
  DWORD timeout_ms = 10000;
  setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
             reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));

  std::string head;
  if (!ReadRequestHead(client, &head))
    return;

  // Request line: "GET /path HTTP/1.1"
  size_t eol = head.find("\r\n");
  std::string request_line = head.substr(0, eol);
  std::istringstream rl(request_line);
  std::string method, target, version;
  rl >> method >> target >> version;
  if (method.empty() || target.empty()) {
    SendError(client, 400, "Bad Request", "Malformed request line");
    return;
  }
  if (method != "GET" && method != "HEAD") {
    SendError(client, 405, "Method Not Allowed",
              "Only GET and HEAD are supported");
    return;
  }

  // Strip query string.
  size_t q = target.find('?');
  std::string path = q == std::string::npos ? target : target.substr(0, q);
  if (path.empty())
    path = "/";

  std::string resolved;
  bool is_dir = false;
  if (!ResolvePath(directory, path, &resolved, &is_dir)) {
    // Distinguish traversal (403) from missing (404) is not
    // recoverable from ResolvePath alone; both are safe to report
    // as 404 like http.server does for missing files.
    SendError(client, 404, "Not Found", "File not found");
    return;
  }

  if (is_dir) {
    namespace fs = std::filesystem;
    fs::path index = fs::path(resolved) / "index.html";
    std::error_code ec;
    if (fs::is_regular_file(index, ec))
      resolved = index.generic_string();
    else {
      std::string listing = DirectoryListing(resolved, path);
      SendAll(client, HttpHead(200, "OK",
                               "text/html; charset=utf-8",
                               listing.size()));
      if (method == "GET")
        SendAll(client, listing);
      return;
    }
  }

  std::ifstream file(resolved, std::ios::binary);
  if (!file) {
    SendError(client, 404, "Not Found", "File not found");
    return;
  }
  std::ostringstream buf;
  buf << file.rdbuf();
  std::string body = buf.str();

  SendAll(client, HttpHead(200, "OK", ContentTypeFor(resolved),
                           body.size()));
  if (method == "GET")
    SendAll(client, body);
}

void AcceptLoop(std::shared_ptr<PreviewServer> server) {
  while (!server->stop.load()) {
    fd_set readfds;
    FD_ZERO(&readfds);
    FD_SET(server->listen_socket, &readfds);
    timeval tv{0, 200000};  // 200 ms poll so stop is noticed quickly
    int sel = select(0, &readfds, nullptr, nullptr, &tv);
    if (sel <= 0)
      continue;
    if (!FD_ISSET(server->listen_socket, &readfds))
      continue;

    SOCKET client = accept(server->listen_socket, nullptr, nullptr);
    if (client == INVALID_SOCKET)
      continue;
    HandleClient(client, server->directory);
    closesocket(client);
  }
  if (server->listen_socket != INVALID_SOCKET) {
    closesocket(server->listen_socket);
    server->listen_socket = INVALID_SOCKET;
  }
}

// Creates a bound+listening loopback socket for `port`. Returns
// INVALID_SOCKET and fills error on failure.
SOCKET CreateListenSocket(int port, std::string* error) {
  SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s == INVALID_SOCKET) {
    *error = "socket() failed";
    return INVALID_SOCKET;
  }

  // No SO_REUSEADDR: on Windows it would let a second socket bind a
  // port that is already listening, defeating the duplicate check.

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<u_short>(port));
  inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

  if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    *error = "bind() failed (port " + std::to_string(port) +
             " may be in use)";
    closesocket(s);
    return INVALID_SOCKET;
  }
  if (listen(s, 8) != 0) {
    *error = "listen() failed";
    closesocket(s);
    return INVALID_SOCKET;
  }
  return s;
}

#endif  // _WIN32

ToolResult StartPreviewServer(const json11::Json& args) {
#ifdef _WIN32
  std::string directory = ArgString(args, "directory");
  int port = ArgInt(args, "port", 8000);
  if (directory.empty())
    return Err("directory is required");
  namespace fs = std::filesystem;
  std::error_code ec;
  if (!fs::is_directory(directory, ec))
    return Err("Directory " + directory + " not found");
  if (port < 1 || port > 65535)
    return Err("port must be between 1 and 65535");

  EnsureWsa();

  {
    std::lock_guard<std::mutex> lock(g_servers_mutex);
    if (g_servers.find(port) != g_servers.end())
      return Err("Preview server may already be running on port " +
                 std::to_string(port));
  }

  auto server = std::make_unique<PreviewServer>();
  server->port = port;
  server->directory = fs::absolute(directory, ec).generic_string();
  if (ec)
    server->directory = directory;

  std::string sock_error;
  server->listen_socket = CreateListenSocket(port, &sock_error);
  if (server->listen_socket == INVALID_SOCKET)
    return Err("Failed to start preview server: " + sock_error);

  {
    std::lock_guard<std::mutex> lock(g_servers_mutex);
    auto shared = std::shared_ptr<PreviewServer>(server.release());
    shared->thread = std::thread(AcceptLoop, shared);
    g_servers[port] = shared;
  }
  return Ok("Preview server started: http://localhost:" +
            std::to_string(port) + "/");
#else
  (void)args;
  return Err("preview servers are only supported on Windows");
#endif
}

ToolResult StopPreviewServer(const json11::Json& args) {
#ifdef _WIN32
  int port = ArgInt(args, "port", 8000);

  std::shared_ptr<PreviewServer> server;
  {
    std::lock_guard<std::mutex> lock(g_servers_mutex);
    auto it = g_servers.find(port);
    if (it == g_servers.end())
      return Err("No preview server found for port " +
                 std::to_string(port));
    server = it->second;
    g_servers.erase(it);
  }

  server->stop.store(true);
  // Wake the accept loop if it is parked in select()/accept().
  SOCKET wake = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (wake != INVALID_SOCKET) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<u_short>(port));
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    connect(wake, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    closesocket(wake);
  }
  if (server->thread.joinable())
    server->thread.join();
  return Ok("Preview server stopped on port " + std::to_string(port));
#else
  (void)args;
  return Err("preview servers are only supported on Windows");
#endif
}

}  // namespace

void RegisterPreviewTools(ToolRegistry* registry) {
  registry->Add(
      "start_preview_server",
      "Start a simple HTTP server to preview exported sprites. "
      "Serves files from the given directory over http://localhost:port/.",
      MakeSchema({{"directory", SchemaProp("string", "Directory to serve")},
                  {"port", SchemaProp("integer",
                                      "Port to bind (default 8000)")}},
                 {"directory"}),
      StartPreviewServer);

  registry->Add(
      "stop_preview_server",
      "Stop the preview HTTP server for a given port.",
      MakeSchema({{"port", SchemaProp("integer", "Port to stop (default 8000)")}}),
      StopPreviewServer);
}

}  // namespace aseprite_mcp

// SPDX-FileCopyrightText: 2026 Reion Wong <reionwong@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

// App Center: curated applications, installed packages, pacman search and AUR
// search. Package-manager work runs on base::Process so the UI never blocks.

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "base/i18n.h"
#include "base/locale.h"
#include "base/paths.h"
#include "base/process.h"
#include "base/settings.h"
#include "base/timer.h"
#include "pages/appcenter/appcenter.h"
#include "pages/appcenter/packages.h"
#include "ui/application.h"
#include "ui/button.h"
#include "ui/dialog_window.h"
#include "ui/text_area.h"
#include "ui/window.h"
#include "ui/color_provider.h"
#include "ui/image_view.h"
#include "ui/label.h"
#include "ui/layout.h"
#include "ui/list_view.h"
#include "ui/search_field.h"
#include "ui/segmented_control.h"
#include "widgets/card.h"
#include "widgets/formdialog.h"
#include "widgets/listrow.h"
#include "widgets/picture.h"
#include "widgets/metrics.h"
#include "widgets/sections.h"
#include "window/page.h"
#include "window/pagelist.h"
#include "window/settingswindow.h"

using namespace cutefish;
using namespace cutefish::ui;
using cutefish::i18n::tr;

namespace settings {

namespace {

constexpr const char* kJson = "appcenter/apps.json";
constexpr const char* kIconDir = "/usr/share/cutefish-settings/appcenter/icons";
constexpr const char* kRemoteCatalogUrl =
    "https://raw.githubusercontent.com/mmlo/cutefish-arch/main/catalog/apps.json";
constexpr int kMaxResults = 120;

static std::string userCacheDir()
{
    if (const char* xdg = std::getenv("XDG_CACHE_HOME"); xdg && *xdg)
        return std::string(xdg) + "/cutefish/appcenter";
    if (const char* home = std::getenv("HOME"); home && *home)
        return std::string(home) + "/.cache/cutefish/appcenter";
    return "/tmp/cutefish-appcenter-cache";
}

static std::string remoteCatalogUrl()
{
    if (const char* env = std::getenv("CUTEFISH_APPCENTER_CATALOG_URL"); env && *env)
        return env;
    return kRemoteCatalogUrl;
}

static std::string cachedCatalogPath() { return userCacheDir() + "/apps.json"; }
static std::string cachedIconDir() { return userCacheDir() + "/icons"; }

static std::string readCatalogText()
{
    for (const std::string& candidate : {cachedCatalogPath(), dataPath(kJson)}) {
        std::ifstream file(candidate);
        if (!file.is_open()) continue;
        std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        if (text.find("\"categories\"") != std::string::npos)
            return text;
    }
    return {};
}

// ─── Essential packages that cannot be removed via UI ───
static const std::unordered_set<std::string> kProtectedPackages = {
    "base", "linux", "linux-firmware", "systemd", "glibc", "gcc-libs",
    "bash", "coreutils", "filesystem", "util-linux", "shadow",
    "procps-ng", "pacman", "archlinux-keyring", "systemd-sysvcompat",
    "cutefish-toolkit", "cutefish-framework", "cutefish-compositor",
    "cutefish-core", "cutefish-settings", "cutefish-icons",
    "sddm", "networkmanager", "openssh", "dbus"
};

static bool isProtected(const std::string& name)
{
    return kProtectedPackages.count(name) != 0;
}

struct Localized {
    std::string en, pt;
    std::string get() const;
};

std::string Localized::get() const
{
    auto pickLang = []() -> std::string {
        // Match Cutefish Settings' Language page: [Language]/language in services.conf,
        // then system locale (LANGUAGE / LC_MESSAGES / LANG / base::Locale::systemLanguage()).
        base::Settings settings(base::paths::cutefishConfig("services"));
        std::string lang = settings.stringValue("Language/language", "");
        if (lang.empty()) {
            const auto prefs = settings.stringListValue("Language/preferredLanguages", {});
            if (!prefs.empty())
                lang = prefs.front();
        }
        if (lang.empty())
            lang = settings.stringValue("Appearance/Language", "");
        if (lang.empty())
            lang = base::Locale::systemLanguage();
        if (lang.empty()) {
            for (const char* var : {"LANGUAGE", "LC_ALL", "LC_MESSAGES", "LANG"}) {
                if (const char* val = std::getenv(var); val && *val) {
                    lang = val;
                    break;
                }
            }
        }
        return lang;
    };
    const std::string lang = pickLang();
    const bool portuguese = lang.rfind("pt", 0) == 0;
    return portuguese ? (pt.empty() ? en : pt) : en;
}

struct App {
    std::string key, name, icon, source, package, meta;
    Localized summary, description;
};
struct Category {
    std::string id;
    Localized name;
    std::string requiresKey;
    Localized requiresMessage;
    std::vector<App> apps;
};

std::vector<Category> parseCategories(const std::string& text)
{
    std::vector<Category> result;
    if (text.empty()) return result;

    auto readStr = [](const std::string& scope, const std::string& field) -> std::string {
        const std::string needle = "\"" + field + "\"";
        size_t f = scope.find(needle);
        if (f == std::string::npos) return {};
        size_t colon = scope.find(':', f + needle.size());
        if (colon == std::string::npos) return {};
        size_t q1 = scope.find('"', colon + 1);
        if (q1 == std::string::npos) return {};
        std::string out;
        for (size_t i = q1 + 1; i < scope.size(); ++i) {
            if (scope[i] == '\\' && i + 1 < scope.size()) {
                out += scope[++i];
            } else if (scope[i] == '"') {
                return out;
            } else {
                out += scope[i];
            }
        }
        return {};
    };
    auto readLoc = [&readStr](const std::string& scope, const std::string& field) -> Localized {
        const std::string needle = "\"" + field + "\"";
        size_t f = scope.find(needle);
        Localized value;
        if (f == std::string::npos) return value;
        size_t br = scope.find('{', f);
        size_t brace = scope.find('}', br);
        if (br == std::string::npos || brace == std::string::npos) return value;
        const std::string inner = scope.substr(br, brace - br + 1);
        value.en = readStr(inner, "en");
        value.pt = readStr(inner, "pt");
        return value;
    };

    size_t pos = 0;
    while (true) {
        size_t c = text.find("\"apps\"", pos);
        if (c == std::string::npos) break;
        size_t bracket = text.find('[', c);
        size_t end = text.find("\n    }", bracket);
        if (bracket == std::string::npos) break;
        if (end == std::string::npos) end = text.size();

        Category category;
        size_t metadata = text.rfind("\"id\"", c);
        if (metadata == std::string::npos) break;
        const std::string header = text.substr(metadata, c - metadata);
        category.id = readStr(header, "id");
        category.name = readLoc(header, "name");
        category.requiresKey = readStr(header, "requires");
        category.requiresMessage = readLoc(header, "requiresMessage");

        size_t appPos = bracket;
        while (true) {
            size_t start = text.find('{', appPos);
            if (start == std::string::npos || start > end) break;
            int depth = 0;
            size_t finish = std::string::npos;
            for (size_t i = start; i < text.size(); ++i) {
                if (text[i] == '{') ++depth;
                else if (text[i] == '}' && --depth == 0) { finish = i; break; }
            }
            if (finish == std::string::npos) break;
            const std::string object = text.substr(start, finish - start + 1);
            App app;
            app.key = readStr(object, "key");
            app.name = readStr(object, "name");
            app.summary = readLoc(object, "summary");
            app.description = readLoc(object, "description");
            app.icon = readStr(object, "icon");
            app.source = readStr(object, "source");
            app.package = readStr(object, "package");
            app.meta = readStr(object, "meta");
            if (!app.key.empty()) category.apps.push_back(std::move(app));
            appPos = finish + 1;
        }
        result.push_back(std::move(category));
        pos = end + 1;
    }
    return result;
}

} // namespace (anonymous — InstalledChecker & CatalogSyncer are in settings:: directly below)

// ─── Async remote catalog syncer (cache-first, stale-while-revalidate) ───
// Fetches apps.json from GitHub in the background with short timeouts, validates
// JSON, caches new icons locally, and notifies the page if anything changed.
class CatalogSyncer
{
public:
    CatalogSyncer()
        : m_process(&Application::instance()->loop())
    {
        m_process.onStandardOutput = [this](std::string_view text) { m_output += text; };
        m_process.onStandardError = [this](std::string_view) {};
        m_process.onFinished = [this](int code, bool) {
            if (code == 0 && m_output.find("SYNC_CHANGED") != std::string::npos && onUpdated)
                onUpdated();
        };
    }

    void sync()
    {
        if (m_process.isRunning()) return;
        m_output.clear();
        const std::string cache = userCacheDir();
        const std::string url = remoteCatalogUrl();
        const std::string script = R"(
set -e
CACHE="$1"
URL="$2"
SYS_ICONS="$3"
mkdir -p "$CACHE/icons"
TMP="$CACHE/apps.json.tmp"
ETAG="$CACHE/apps.etag"
OLD="$CACHE/apps.json"

CURL_ARGS=(-fsSL --connect-timeout 5 --max-time 15 -A "CutefishAppCenter/1.0")
if [ -f "$ETAG" ] && [ -f "$OLD" ]; then
    CURL_ARGS+=(--etag-compare "$ETAG")
fi
CURL_ARGS+=(--etag-save "$ETAG.tmp" -o "$TMP" "$URL")

changed=0
if curl "${CURL_ARGS[@]}" 2>/dev/null; then
    if [ -s "$TMP" ] && python3 -c "import json,sys; d=json.load(open(sys.argv[1])); assert isinstance(d.get('categories'), list) and len(d['categories'])>0" "$TMP" 2>/dev/null; then
        if ! cmp -s "$TMP" "$OLD" 2>/dev/null; then
            mv -f "$TMP" "$OLD"
            changed=1
        else
            rm -f "$TMP"
        fi
        [ -f "$ETAG.tmp" ] && mv -f "$ETAG.tmp" "$ETAG"
    else
        rm -f "$TMP" "$ETAG.tmp"
    fi
else
    rm -f "$TMP" "$ETAG.tmp"
fi

# Download any missing icons referenced by the cached catalog
if [ -f "$OLD" ]; then
    python3 - "$OLD" "$CACHE/icons" "$SYS_ICONS" <<'PY' 2>/dev/null || true
import json, os, sys, urllib.request
data = json.load(open(sys.argv[1]))
cdir, sdir = sys.argv[2], sys.argv[3]
downloaded = 0
for cat in data.get("categories", []):
    for app in cat.get("apps", []):
        url = app.get("icon", "")
        if not url.startswith("https://"):
            continue
        name = url.rsplit("/", 1)[-1]
        if not name or "/" in name or ".." in name:
            continue
        if (os.path.exists(os.path.join(cdir, name)) and os.path.getsize(os.path.join(cdir, name)) > 0) or \
           (os.path.exists(os.path.join(sdir, name)) and os.path.getsize(os.path.join(sdir, name)) > 0):
            continue
        try:
            req = urllib.request.Request(url, headers={"User-Agent": "CutefishAppCenter/1.0"})
            with urllib.request.urlopen(req, timeout=8) as r:
                raw = r.read()
            if raw:
                with open(os.path.join(cdir, name), "wb") as f:
                    f.write(raw)
                downloaded += 1
        except Exception:
            pass
if downloaded > 0:
    print("ICONS_DOWNLOADED")
PY
fi

if [ "$changed" = "1" ]; then
    echo "SYNC_CHANGED"
fi
)";
        m_process.start("/bin/bash", {"-c", script, "sync", cache, url, kIconDir});
    }

    std::function<void()> onUpdated;

private:
    base::Process m_process;
    std::string m_output;
};

// ─── Async installed-state checker ───
// Runs all checks in a single background process instead of 16 blocking
// std::system() calls. Returns results via callback on the UI thread.
// Defined in namespace settings (not anonymous) so AppCenterPage can hold it
// as a std::unique_ptr<InstalledChecker> with a forward declaration in the header.

class InstalledChecker
{
public:
    InstalledChecker()
        : m_process(&Application::instance()->loop())
    {
        m_process.onStandardOutput = [this](std::string_view text) { m_output += text; };
        m_process.onStandardError = [this](std::string_view) {};
        m_process.onFinished = [this](int, bool) {
            if (onResults) {
                std::unordered_set<std::string> installed;
                std::istringstream stream(m_output);
                std::string line;
                while (std::getline(stream, line)) {
                    if (!line.empty() && line.back() == '\n')
                        line.pop_back();
                    if (!line.empty())
                        installed.insert(line);
                }
                onResults(std::move(installed));
            }
        };
    }

    void check(const std::vector<std::pair<std::string, std::string>>& checks)
    {
        if (m_process.isRunning()) return;
        m_output.clear();

        // Build a small inline script that tests each key and prints installed ones
        std::string script = "#!/bin/bash\n";
        for (const auto& [key, test] : checks)
            script += "if " + test + " 2>/dev/null; then echo '" + key + "'; fi\n";

        // Write to temp file and execute
        const std::string tmpScript = "/tmp/cutefish-check-installed.sh";
        {
            std::ofstream f(tmpScript);
            f << script;
        }
        m_process.start("/bin/bash", {tmpScript});
    }

    std::function<void(std::unordered_set<std::string>)> onResults;

private:
    base::Process m_process;
    std::string m_output;
};

namespace { // anonymous — helpers below are TU-local

// ─── Unified app → detection mapping ───
// Avoids duplicating 26 if-chains between checkCommand() and installedNow().
// Each entry describes how to detect whether a curated app is installed.

enum class DetectKind { Pacman, Npm, FilePath };

struct AppDetect {
    const char* key;
    DetectKind kind;
    const char* target;         // package name or path pattern
    const char* altPath;        // secondary path for file checks (nullable)
};

static const AppDetect kAppDetect[] = {
    {"browser-chromium",  DetectKind::Pacman,   "chromium",                  nullptr},
    {"browser-firefox",   DetectKind::Pacman,   "firefox",                   nullptr},
    {"browser-chrome",    DetectKind::Pacman,   "google-chrome",             nullptr},
    {"browser-brave",     DetectKind::Pacman,   "brave-bin",                 nullptr},
    {"browser-opera",     DetectKind::Pacman,   "opera",                     nullptr},
    {"browser-edge",      DetectKind::Pacman,   "microsoft-edge-stable-bin", nullptr},
    {"browser-vivaldi",   DetectKind::Pacman,   "vivaldi",                   nullptr},
    {"tools-1password",   DetectKind::Pacman,   "1password",                 nullptr},
    {"tools-vscode",      DetectKind::Pacman,   "visual-studio-code-bin",    nullptr},
    {"tools-docker",      DetectKind::Pacman,   "docker",                    nullptr},
    {"tools-telegram",    DetectKind::Pacman,   "telegram-desktop",          nullptr},
    {"tools-discord",     DetectKind::Pacman,   "discord",                   nullptr},
    {"tools-spotify",     DetectKind::Pacman,   "spotify",                   nullptr},
    {"tools-vlc",         DetectKind::Pacman,   "vlc",                       nullptr},
    {"tools-libreoffice", DetectKind::Pacman,   "libreoffice-fresh",         nullptr},
    {"tools-gimp",        DetectKind::Pacman,   "gimp",                      nullptr},
    {"tools-obs",         DetectKind::Pacman,   "obs-studio",                nullptr},
    {"tools-steam",       DetectKind::Pacman,   "steam",                     nullptr},
    {"ai-chatgpt",        DetectKind::Pacman,   "chatgpt-desktop",           nullptr},
    {"ai-claude-desktop", DetectKind::Pacman,   "claude-desktop",            nullptr},
    {"ai-claude-cli",     DetectKind::Npm,      "@anthropic-ai/claude-code", nullptr},
    {"ai-opencode",       DetectKind::Npm,      "opencode-ai",               nullptr},
    {"ai-codex-cli",      DetectKind::Npm,      "@openai/codex",             nullptr},
    {"ai-codex-gui",      DetectKind::Pacman,   "chatgpt-bin",               nullptr},
    {"ai-grok",           DetectKind::FilePath, ".grok/bin/grok",            ".local/bin/grok"},
    {"ai-agy",            DetectKind::FilePath, ".local/bin/agy",            nullptr},
    {"ai-antigravity",    DetectKind::FilePath, "/usr/bin/antigravity",      nullptr},
    {"ai-antigravity-ide",DetectKind::FilePath, "/usr/bin/antigravity-ide",  nullptr},
    {"compat-waydroid",   DetectKind::FilePath, "/var/lib/waydroid/waydroid.cfg", nullptr},
    {"compat-wine",       DetectKind::Pacman,   "wine",                      nullptr},
    {"compat-bottles",    DetectKind::Pacman,   "bottles",                   nullptr},
    {"compat-winboat",    DetectKind::Pacman,   "winboat-bin",               nullptr},
};

static const AppDetect* findDetect(const std::string& key)
{
    for (const auto& d : kAppDetect)
        if (key == d.key) return &d;
    return nullptr;
}

static std::string homePath()
{
    const char* h = std::getenv("HOME");
    return h ? h : "/root";
}

static bool isSafePackageToken(const std::string& value)
{
    if (value.empty() || value[0] == '-' || value.find("..") != std::string::npos)
        return false;
    for (char c : value) {
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_' && c != '.' && c != '+' && c != '@' && c != '/')
            return false;
    }
    return true;
}

// Build a shell test command for the async InstalledChecker.
// Supports both built-in kAppDetect entries and declarative remote catalog entries.
static std::string checkCommand(const std::string& key, const std::string& source = {}, const std::string& package = {})
{
    if (key == "compat-waydroid")
        return "/usr/local/lib/cutefish-extras/waydroid-helper.sh status >/dev/null";
    if (source == "android") {
        const std::string pkg = package.empty() ? key : package;
        if (!isSafePackageToken(pkg)) return "false";
        return "/usr/local/lib/cutefish-extras/waydroid-helper.sh is-installed " + pkg + " >/dev/null";
    }
    if (source == "windows") {
        const std::string pkg = package.empty() ? key : package;
        if (!isSafePackageToken(pkg)) return "false";
        return "/usr/local/lib/cutefish-extras/wine-helper.sh is-installed " + pkg + " >/dev/null";
    }
    const auto* d = findDetect(key);
    if (!d) {
        const std::string pkg = package.empty() ? key : package;
        if (!isSafePackageToken(pkg))
            return "false";
        if (source == "npm")
            return "npm ls -g --depth=0 " + pkg + " >/dev/null";
        return "pacman -Q " + pkg + " >/dev/null";
    }
    switch (d->kind) {
    case DetectKind::Pacman:
        return std::string("pacman -Q ") + d->target + " >/dev/null";
    case DetectKind::Npm:
        return std::string("npm ls -g --depth=0 ") + d->target + " >/dev/null";
    case DetectKind::FilePath: {
        const std::string h = homePath();
        // Absolute paths start with '/', relative are under $HOME
        auto resolve = [&](const char* p) -> std::string {
            return (p[0] == '/') ? p : (h + "/" + p);
        };
        std::string cmd = "test -e " + resolve(d->target);
        if (d->altPath)
            cmd += " -o -e " + resolve(d->altPath);
        return cmd;
    }
    }
    return "false";
}

// Synchronous single-key check (used after install/uninstall for one app)
static bool installedNow(const std::string& key, const std::string& source = {}, const std::string& package = {})
{
    if (key == "compat-waydroid")
        return std::system("/usr/local/lib/cutefish-extras/waydroid-helper.sh status >/dev/null 2>&1") == 0;
    if (source == "android") {
        const std::string pkg = package.empty() ? key : package;
        return isSafePackageToken(pkg) &&
               std::system(("/usr/local/lib/cutefish-extras/waydroid-helper.sh is-installed " + pkg + " >/dev/null 2>&1").c_str()) == 0;
    }
    if (source == "windows") {
        const std::string pkg = package.empty() ? key : package;
        if (pkg.rfind("wine-desktop:", 0) == 0) {
            const std::string rel = pkg.substr(13);
            if (rel.empty() || rel.find("..") != std::string::npos) return false;
            return std::filesystem::exists(homePath() + "/.local/share/applications/wine/Programs/" + rel);
        }
        return isSafePackageToken(pkg) &&
               std::system(("/usr/local/lib/cutefish-extras/wine-helper.sh is-installed " + pkg + " >/dev/null 2>&1").c_str()) == 0;
    }
    const auto* d = findDetect(key);
    if (!d) {
        const std::string pkg = package.empty() ? key : package;
        if (!isSafePackageToken(pkg))
            return false;
        if (source == "npm")
            return std::system(("npm ls -g --depth=0 " + pkg + " >/dev/null 2>&1").c_str()) == 0;
        return std::system(("pacman -Q " + pkg + " >/dev/null 2>&1").c_str()) == 0;
    }

    switch (d->kind) {
    case DetectKind::Pacman:
        return isSafePackageToken(d->target) && std::system(("pacman -Q " + std::string(d->target) + " >/dev/null 2>&1").c_str()) == 0;
    case DetectKind::Npm:
        return isSafePackageToken(d->target) && std::system(("npm ls -g --depth=0 " + std::string(d->target) + " >/dev/null 2>&1").c_str()) == 0;
    case DetectKind::FilePath: {
        const std::string h = homePath();
        auto resolve = [&](const char* p) -> std::string {
            return (p[0] == '/') ? p : (h + "/" + p);
        };
        if (std::filesystem::exists(resolve(d->target))) return true;
        if (d->altPath && std::filesystem::exists(resolve(d->altPath))) return true;
        return false;
    }
    }
    return false;
}

// ─── One query at a time per tab; runs off the UI thread ───
class CommandRunner
{
public:
    explicit CommandRunner(size_t tab = 0)
        : m_process(&Application::instance()->loop())
    {
        m_process.onStandardOutput = [this](std::string_view text) {
            m_output += text;
            if (onOutput) onOutput(text);
        };
        m_process.onStandardError = [this](std::string_view text) {
            m_error += text;
            if (onOutput) onOutput(text);
        };
        m_process.onFinished = [this](int code, bool) {
            if (onFinished) onFinished(m_output, m_error, code == 0);
        };
        (void)tab;
    }

    bool run(const std::string& program, const std::vector<std::string>& arguments)
    {
        m_output.clear();
        m_error.clear();
        if (m_process.isRunning()) return false;
        if (!m_process.start(program, arguments)) return false;
        return true;
    }

    bool isRunning() const { return m_process.isRunning(); }

    bool cancel() { return m_process.terminate(); }

    std::function<void(std::string_view)> onOutput;
    std::function<void(const std::string&, const std::string&, bool)> onFinished;

private:
    base::Process m_process;
    std::string m_output;
    std::string m_error;
};

// ─── A foreground modal that shows live output of install/remove ───
// Styled to look like a terminal: monospace font, proper \r handling,
// clean visual hierarchy with status bar and progress indicator.
class InstallDialog : public FormDialog
{
public:
    InstallDialog(SettingsWindow& parent, std::string title)
        : FormDialog(parent, std::move(title), 680)
    {
        setFixedHeight(500);

        // ── Status bar: icon + text at the top ──
        auto* statusRow = content()->addChild<ColumnLayout>();
        statusRow->setSpacing(2);
        statusRow->setLayoutHints({.fillWidth = true});
        m_status = statusRow->addChild<Label>();
        m_status->setLayoutHints({.fillWidth = true});

        // ── Progress indicator (animated) ──
        m_dots = statusRow->addChild<Label>();
        m_dots->setLayoutHints({.fillWidth = true});
        m_dots->setVisible(false);

        // ── Terminal-like log area ──
        // Using a Card to give it a contained, styled look
        auto* termWrapper = content()->addChild<Card>(Card::Style::List);
        termWrapper->setLayoutHints({.fillWidth = true, .fillHeight = true,
                                     .preferredHeight = 340});

        m_log = termWrapper->addChild<TextArea>();
        m_log->setReadOnly(true);
        m_log->setFrameVisible(false);
        m_log->setWrapMode(TextArea::WrapMode::NoWrap);
        m_log->setFont("Noto Mono", 11, 400);
        m_log->setLayoutHints({.fillWidth = true, .fillHeight = true});

        // ── Button row ──
        auto buttons = addButtonRow();
        m_cancel = buttons->addChild<DialogButton>(tr("Cancel"));
        m_cancel->setDestructive(true);
        m_cancel->onClicked = [this] { cancel(); };
        m_close = buttons->addChild<DialogButton>(tr("Close"), true);
        m_close->setEnabled(false);
        m_close->onClicked = [this] { requestClose(); };

        canClose = [this] { return !m_runner.isRunning(); };
        onClosed = [this] {
            stopProgress();
            if (m_button) m_button->setEnabled(true);
            if (onDone) onDone(false);
        };

        m_runner.onOutput = [this](std::string_view text) { append(text); };
        m_runner.onFinished = [this](const std::string&, const std::string&, bool ok) {
            finish(ok);
        };

        // Progress animation timer
        m_progressTimer = std::make_unique<base::Timer>(&Application::instance()->loop());
        m_progressTimer->setSingleShot(false);
        m_progressTimer->onTimeout = [this] {
            static const char* frames[] = {"⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"};
            m_dotCount = (m_dotCount + 1) % 10;
            m_dots->setText(std::string("  ") + frames[m_dotCount] + "  " + tr("Working…"));
        };
    }

    void run(const std::string& program, const std::vector<std::string>& arguments,
             Button* button, std::function<void(bool)> done)
    {
        m_button = button;
        onDone = std::move(done);
        m_lines.clear();
        m_lines.push_back({});
        m_log->setText({});
        m_status->setText(std::string("▶  ") + tr("Running…"));
        m_cancel->setVisible(true);
        m_cancel->setEnabled(true);
        m_close->setEnabled(false);

        // Show the command being run with prompt style
        std::string command = program;
        for (const auto& argument : arguments)
            command += " " + argument;
        append(std::string("❯ ") + command + "\n\n");

        startProgress();
        show();
        if (window())
            window()->activate();
        if (!m_runner.run(program, arguments)) {
            append(std::string("⚠  ") + tr("Could not start the command.") + "\n");
            m_status->setText(std::string("❌  ") + tr("Failed to start the command"));
            finish(false);
        }
    }

private:
    void startProgress()
    {
        m_dotCount = 0;
        m_dots->setVisible(true);
        m_dots->setText(std::string("  ⠋  ") + tr("Working…"));
        m_progressTimer->start(std::chrono::milliseconds(100));
    }
    void stopProgress()
    {
        m_progressTimer->stop();
        m_dots->setVisible(false);
    }

    // ── Core: handles \r (carriage return) properly ──
    // Tools like curl, wget, pacman use \r to overwrite the current line
    // with updated progress. We simulate this by replacing the last line
    // in our buffer instead of appending endlessly.
    void append(std::string_view text)
    {
        for (size_t i = 0; i < text.size(); ++i) {
            char c = text[i];
            if (c == '\r') {
                // \r\n = normal newline
                if (i + 1 < text.size() && text[i + 1] == '\n') {
                    m_lines.push_back({});
                    ++i;
                } else {
                    // Pure \r = overwrite current line (curl/wget progress)
                    if (!m_lines.empty())
                        m_lines.back().clear();
                }
            } else if (c == '\n') {
                m_lines.push_back({});
            } else {
                if (m_lines.empty())
                    m_lines.push_back({});
                m_lines.back() += c;
            }
        }

        // Limit total lines
        constexpr size_t kMaxLines = 2000;
        if (m_lines.size() > kMaxLines) {
            m_lines.erase(m_lines.begin(),
                          m_lines.begin() + static_cast<long>(m_lines.size() - kMaxLines));
        }

        rebuildDisplay();
    }

    void rebuildDisplay()
    {
        std::string display;
        display.reserve(m_lines.size() * 80);
        for (size_t i = 0; i < m_lines.size(); ++i) {
            if (i > 0) display += '\n';
            display += m_lines[i];
        }
        m_log->setText(display);
    }

    void finish(bool ok)
    {
        stopProgress();
        if (ok) {
            m_status->setText(std::string("✅  ") + tr("Finished successfully"));
            append(std::string("\n✅ ") + tr("Done") + "\n");
        } else {
            if (m_status->text().find("Failed to start") == std::string::npos)
                m_status->setText(std::string("❌  ") + tr("Failed or cancelled"));
            append(std::string("\n❌ ") + tr("Process exited with errors") + "\n");
        }
        m_cancel->setVisible(false);
        m_close->setEnabled(true);
        if (m_button) m_button->setEnabled(true);
        m_close->setPrimary(true);
        if (window())
            window()->activate();
        if (onDone) {
            auto done = std::move(onDone);
            onDone = {};
            done(ok);
        }
    }
    void cancel()
    {
        if (!m_runner.isRunning())
            return;
        m_status->setText(std::string("⏳  ") + tr("Cancelling…"));
        m_cancel->setEnabled(false);
        m_runner.cancel();
    }

    CommandRunner m_runner;
    Label* m_status = nullptr;
    Label* m_dots = nullptr;
    TextArea* m_log = nullptr;
    DialogButton* m_cancel = nullptr;
    DialogButton* m_close = nullptr;
    Button* m_button = nullptr;
    std::vector<std::string> m_lines;
    std::function<void(bool)> onDone;
    std::unique_ptr<base::Timer> m_progressTimer;
    int m_dotCount = 0;
};

// ─── Confirm dialog before uninstall ───
class ConfirmDialog : public FormDialog
{
public:
    ConfirmDialog(SettingsWindow& parent, const std::string& appName)
        : FormDialog(parent, tr("Confirm Uninstall"), 420)
    {
        setFixedHeight(180);
        auto* label = content()->addChild<Label>(
            std::string(tr("Are you sure you want to uninstall")) + " \"" + appName + "\"?");
        label->setLayoutHints({.fillWidth = true});
        // Label does not have WrapMode; use a fixed height instead
        label->setLayoutHints({.fillWidth = true, .preferredHeight = 50});

        auto buttons = addButtonRow();
        auto* cancelBtn = buttons->addChild<DialogButton>(tr("Cancel"), true);
        cancelBtn->onClicked = [this] { m_confirmed = false; requestClose(); };
        auto* confirmBtn = buttons->addChild<DialogButton>(tr("Uninstall"));
        confirmBtn->setDestructive(true);
        confirmBtn->onClicked = [this] { m_confirmed = true; requestClose(); };

        onClosed = [this] {
            if (onResult) onResult(m_confirmed);
        };
    }

    std::function<void(bool)> onResult;

private:
    bool m_confirmed = false;
};

class CuratedRow : public ListRow
{
public:
    void syncInstalled(bool installed) { m_installed = installed; refresh(); }
    void setLocked(bool locked) { m_locked = locked; refresh(); }
    void setUpdateInfo(const std::string& versionTransition)
    {
        m_updateInfo = versionTransition;
        refresh();
    }

    CuratedRow(SettingsWindow& window, const App& app, bool installed,
               std::function<void()> onUpdated = {},
               std::function<void()> onStateChanged = {})
        : m_window(window)
        , m_app(app)
        , m_installed(installed)
        , m_onUpdated(std::move(onUpdated))
        , m_onStateChanged(std::move(onStateChanged))
    {
        setInteractive(false);
        setMinimumRowHeight(metrics::twoLineRowHeight);
        auto icon = setLeading<ImageView>(iconPath(app.icon));
        icon->setFillMode(ImageView::FillMode::PreserveAspectFit);
        icon->setSourceSize({36, 36});
        icon->setCornerRadius(8);
        icon->setLayoutHints({.preferredWidth = 36, .preferredHeight = 36,
                              .maximumWidth = 36, .maximumHeight = 36});

        auto texts = addContent<ColumnLayout>();
        texts->setSpacing(metrics::textSpacing);
        texts->setLayoutHints({.fillWidth = true, .verticalAlignment = Alignment::Center});
        auto name = texts->addChild<Label>(app.name);
        name->setElide(Label::Elide::Right);
        name->setLayoutHints({.fillWidth = true});
        m_summary = texts->addChild<Label>(app.summary.get());
        m_summary->setElide(Label::Elide::Right);
        m_summary->setLayoutHints({.fillWidth = true});

        m_button = addContent<Button>();
        m_button->setLayoutHints({.preferredWidth = 108, .maximumWidth = 108});
        m_button->onClicked = [this] { run(); };
        refresh();
    }

    const std::string& key() const { return m_app.key; }

private:
    std::string iconBasename(const std::string& url) const
    {
        const size_t slash = url.find_last_of('/');
        return (slash != std::string::npos) ? url.substr(slash + 1) : url;
    }
    std::string iconPath(const std::string& url) const
    {
        const std::string name = iconBasename(url);
        if (name.empty()) return {};
        const std::string cached = cachedIconDir() + "/" + name;
        if (std::filesystem::exists(cached)) return cached;
        const std::string local = std::string(kIconDir) + "/" + name;
        return std::filesystem::exists(local) ? local : std::string();
    }
    void refresh()
    {
        if (m_locked) {
            m_summary->setText(m_app.summary.get());
            m_button->setText(tr("Locked"));
            m_button->setEnabled(false);
            return;
        }
        if (!m_dialogOpen)
            m_button->setEnabled(true);
        if (m_installed && !m_updateInfo.empty()) {
            m_summary->setText(std::string("⬆ ") + tr("Update available") + ": " + m_updateInfo);
            m_button->setText(tr("Update"));
        } else {
            m_summary->setText(m_app.summary.get());
            m_button->setText(m_installed ? tr("Uninstall") : tr("Install"));
        }
    }
    void run()
    {
        if (m_dialogOpen || m_locked) return;

        // If an update is available, run the update directly (no uninstall confirmation)
        if (m_installed && !m_updateInfo.empty()) {
            doUpdateAction();
            return;
        }

        // If uninstalling, show confirmation first
        if (m_installed) {
            m_confirmDialog = std::make_unique<ConfirmDialog>(m_window, m_app.name);
            m_confirmDialog->onResult = [this](bool confirmed) {
                m_confirmDialog.reset();
                if (confirmed)
                    doInstallAction();
            };
            m_confirmDialog->show();
            return;
        }
        doInstallAction();
    }

    void doUpdateAction()
    {
        m_dialogOpen = true;
        m_button->setEnabled(false);
        m_dialog.reset();
        m_dialog = std::make_unique<InstallDialog>(m_window, m_app.name);
        auto finishCb = [this](bool ok) {
            m_dialogOpen = false;
            m_installed = installedNow(m_app.key, m_app.source, m_app.package);
            if (ok) m_updateInfo.clear();
            refresh();
            if (ok && m_onUpdated) m_onUpdated();
            if (m_onStateChanged) m_onStateChanged();
        };
        m_dialog->onClosed = [this] {
            m_dialogOpen = false;
            m_installed = installedNow(m_app.key, m_app.source, m_app.package);
            refresh();
            if (m_onStateChanged) m_onStateChanged();
        };
        std::vector<std::string> args;
        if (m_app.source == "aur" && !m_app.package.empty()) {
            args = {"update-aur", m_app.package};
        } else if (m_app.source == "npm" && !m_app.package.empty()) {
            args = {"update-npm", m_app.package};
        } else if (m_app.source == "android" && !m_app.package.empty()) {
            args = {"update-android", m_app.package};
        } else if (m_app.source == "windows" && !m_app.package.empty()) {
            args = {"update-windows", m_app.package};
        } else {
            // Official Arch packages always upgrade via full pacman -Syu to avoid partial upgrades
            args = {"system-update"};
        }
        m_dialog->run("/usr/local/lib/cutefish-extras/run-install.sh", args, m_button, finishCb);
    }

    void doInstallAction()
    {
        m_dialogOpen = true;
        m_button->setEnabled(false);
        m_dialog.reset();
        m_dialog = std::make_unique<InstallDialog>(m_window, m_app.name);
        m_dialog->onClosed = [this] {
            m_dialogOpen = false;
            m_installed = installedNow(m_app.key, m_app.source, m_app.package);
            refresh();
            if (m_onStateChanged) m_onStateChanged();
        };
        std::vector<std::string> args;
        if (m_app.source == "android" && !m_app.package.empty()) {
            if (m_installed) {
                args = {"remove-pkg", "android", m_app.package};
            } else {
                args = {"install-pkg", "android", m_app.package, m_app.meta, m_app.name, iconBasename(m_app.icon)};
            }
        } else if (m_app.source == "windows" && !m_app.package.empty()) {
            args = {m_installed ? "remove-pkg" : "install-pkg", "windows", m_app.package};
        } else if (findDetect(m_app.key) || m_app.source == "script" || m_app.package.empty()) {
            args = {m_installed ? m_app.key + "-remove" : m_app.key};
        } else {
            args = {m_installed ? "remove-pkg" : "install-pkg", m_app.source, m_app.package};
        }
        m_dialog->run("/usr/local/lib/cutefish-extras/run-install.sh", args, m_button,
                      [this](bool ok) {
                          m_installed = installedNow(m_app.key, m_app.source, m_app.package);
                          refresh();
                          if (m_onStateChanged) m_onStateChanged();
                          if (ok && m_onUpdated) m_onUpdated();
                      });
    }

    SettingsWindow& m_window;
    App m_app;
    bool m_installed;
    bool m_locked = false;
    std::string m_updateInfo;
    Label* m_summary = nullptr;
    Button* m_button = nullptr;
    bool m_dialogOpen = false;
    std::function<void()> m_onUpdated;
    std::function<void()> m_onStateChanged;
    std::unique_ptr<InstallDialog> m_dialog;
    std::unique_ptr<ConfirmDialog> m_confirmDialog;
};

class PackageRow : public ListRow
{
public:
    PackageRow(SettingsWindow& window)
        : m_window(window)
    {
        setInteractive(false);
        setMinimumRowHeight(metrics::twoLineRowHeight);
        auto texts = addContent<ColumnLayout>();
        texts->setSpacing(metrics::textSpacing);
        texts->setLayoutHints({.fillWidth = true, .verticalAlignment = Alignment::Center});
        m_name = texts->addChild<Label>();
        m_name->setElide(Label::Elide::Right);
        m_name->setLayoutHints({.fillWidth = true});
        m_detail = texts->addChild<Label>();
        m_detail->setElide(Label::Elide::Right);
        m_detail->setLayoutHints({.fillWidth = true});
        m_description = texts->addChild<Label>();
        m_description->setElide(Label::Elide::Right);
        m_description->setLayoutHints({.fillWidth = true});
        m_button = addContent<Button>();
        m_button->setLayoutHints({.preferredWidth = 108, .maximumWidth = 108});
        m_button->onClicked = [this] { run(); };
    }

    void setPackage(const appcenter::Package& package, bool aur, std::function<void()> onChanged)
    {
        m_package = package;
        m_aur = aur;
        this->onChanged = std::move(onChanged);
        m_name->setText(package.name);
        const std::string repoLabel = (package.repository == "android") ? "Android (Waydroid)"
                                    : (package.repository == "windows") ? "Windows (Wine)"
                                                                        : package.repository;
        m_detail->setText(package.version + "  ·  " + repoLabel);
        m_description->setText(package.description);
        m_description->setVisible(!package.description.empty());
        refresh();
    }

    std::function<void()> onChanged;

private:
    void refresh()
    {
        bool prot = isProtected(m_package.name);
        if (prot) {
            m_button->setText(tr("System"));
            m_button->setEnabled(false);
        } else {
            m_button->setText(m_package.installed ? tr("Uninstall") : tr("Install"));
            m_button->setEnabled(true);
        }
    }
    void run()
    {
        if (isProtected(m_package.name)) return;
        if (m_dialogOpen) return;

        // If uninstalling, show confirmation
        if (m_package.installed) {
            m_confirmDialog = std::make_unique<ConfirmDialog>(m_window, m_package.name);
            m_confirmDialog->onResult = [this](bool confirmed) {
                m_confirmDialog.reset();
                if (confirmed)
                    doInstallAction();
            };
            m_confirmDialog->show();
            return;
        }
        doInstallAction();
    }

    void doInstallAction()
    {
        m_dialogOpen = true;
        m_button->setEnabled(false);
        m_dialog.reset();
        m_dialog = std::make_unique<InstallDialog>(m_window, m_package.name);
        const std::string targetId = m_package.id.empty() ? m_package.name : m_package.id;
        auto checkDone = [this, targetId] {
            if (m_package.repository == "android")
                return installedNow(targetId, "android", targetId);
            if (m_package.repository == "windows")
                return installedNow(targetId, "windows", targetId);
            return installedNow(m_package.name);
        };
        m_dialog->onClosed = [this, checkDone] {
            m_dialogOpen = false;
            m_package.installed = checkDone();
            refresh();
            if (onChanged) onChanged();
        };
        std::string program;
        std::vector<std::string> args;
        if (m_package.installed && m_package.repository == "android") {
            program = "/usr/local/lib/cutefish-extras/run-install.sh";
            args = {"remove-pkg", "android", targetId};
        } else if (m_package.installed && m_package.repository == "windows") {
            program = "/usr/local/lib/cutefish-extras/run-install.sh";
            args = {"remove-pkg", "windows", targetId};
        } else if (m_package.installed) {
            program = "/usr/bin/sudo";
            args = {"-n", "/usr/local/lib/cutefish-extras/pacman-wrapper.sh", "remove", m_package.name};
        } else if (m_aur) {
            program = "/usr/local/lib/cutefish-extras/run-install.sh";
            args = {"install-pkg", "aur", m_package.name};
        } else {
            program = "/usr/bin/sudo";
            args = {"-n", "/usr/local/lib/cutefish-extras/pacman-wrapper.sh", "install", m_package.name};
        }
        m_dialog->run(program, args, m_button, [this, checkDone](bool) {
            m_package.installed = checkDone();
            refresh();
            if (onChanged) onChanged();
        });
    }

    SettingsWindow& m_window;
    appcenter::Package m_package;
    bool m_aur = false;
    Label* m_name = nullptr;
    Label* m_detail = nullptr;
    Label* m_description = nullptr;
    Button* m_button = nullptr;
    bool m_dialogOpen = false;
    std::unique_ptr<InstallDialog> m_dialog;
    std::unique_ptr<ConfirmDialog> m_confirmDialog;
};

// One tab: a search field, a virtualised list and a status line.
class PackageTab : public ColumnLayout
{
public:
    PackageTab(SettingsWindow& window, std::string title, bool aur, bool installedOnly)
        : m_window(window)
        , m_title(std::move(title))
        , m_aur(aur)
        , m_installedOnly(installedOnly)
    {
        setSpacing(metrics::xs);
        m_search = addChild<SearchField>(tr("Search packages"));
        m_search->setLayoutHints({.fillWidth = true, .minimumWidth = 420});
        auto schedule = [this] { m_debounce->start(std::chrono::milliseconds(500)); };
        m_search->onTextEdited = schedule;
        m_search->onTextChanged = schedule;
        m_debounce = std::make_unique<base::Timer>(&Application::instance()->loop());
        m_debounce->setSingleShot(true);
        m_debounce->onTimeout = [this] { query(); };

        if (m_installedOnly) {
            m_filterBar = addChild<SegmentedControl>(std::vector<std::string>{tr("All"), tr("Packages")});
            m_filterBar->setLayoutHints({.fillWidth = true});
            m_filterBar->setVisible(false);
            m_filterBar->onCurrentChanged = [this](int index) {
                if (index >= 0 && static_cast<size_t>(index) < m_filterKeys.size()) {
                    m_activeFilter = m_filterKeys[index];
                    present(applyFilters(m_cache, m_search->text()));
                }
            };
        }

        m_list = addChild<ListView>();
        m_list->setLayoutHints({.fillWidth = true, .fillHeight = true, .preferredHeight = 520});
        m_list->setRowHeight(metrics::twoLineRowHeight);
        m_list->setSpacing(0);
        m_list->createItem = [this] { return std::make_unique<PackageRow>(m_window); };
        m_list->bindItem = [this](View* item, size_t row) {
            if (row < m_packages.size()) {
                static_cast<PackageRow*>(item)->setPackage(m_packages[row], m_aur, [this] {
                    if (m_installedOnly) {
                        m_cacheLoaded = false;
                        query();
                    } else {
                        m_list->reload();
                    }
                });
            }
        };

        m_status = addChild<Label>();
        m_status->setLayoutHints({.fillWidth = true});
    }

    void activate()
    {
        if (m_installedOnly) {
            refreshFilterBar();
            m_cacheLoaded = false;
        }
        query();
    }

private:
    void refreshFilterBar()
    {
        if (!m_filterBar) return;
        const bool hasAndroid = installedNow("compat-waydroid");
        const bool hasWindows = installedNow("compat-wine");
        if (!hasAndroid && !hasWindows) {
            m_filterBar->setVisible(false);
            m_activeFilter = "all";
            m_filterKeys = {"all"};
            return;
        }
        std::vector<std::string> labels = {tr("All")};
        m_filterKeys = {"all"};
        if (hasAndroid) {
            labels.push_back("Android");
            m_filterKeys.push_back("android");
        }
        if (hasWindows) {
            labels.push_back("Windows");
            m_filterKeys.push_back("windows");
        }
        labels.push_back(tr("Packages"));
        m_filterKeys.push_back("installed");

        int keepIdx = 0;
        for (size_t i = 0; i < m_filterKeys.size(); ++i) {
            if (m_filterKeys[i] == m_activeFilter) {
                keepIdx = static_cast<int>(i);
                break;
            }
        }
        m_activeFilter = m_filterKeys[keepIdx];
        m_filterBar->setItems(std::move(labels));
        m_filterBar->setCurrentIndex(keepIdx, false);
        m_filterBar->setVisible(true);
    }

    std::vector<appcenter::Package> applyFilters(const std::vector<appcenter::Package>& source,
                                                 const std::string& text) const
    {
        std::vector<appcenter::Package> base;
        if (m_activeFilter == "all") {
            base = source;
        } else {
            for (const auto& pkg : source) {
                if (pkg.repository == m_activeFilter)
                    base.push_back(pkg);
            }
        }
        return appcenter::filter(base, text);
    }

    void clearResults()
    {
        m_packages.clear();
        m_list->setRowCount(0);
        m_list->reload();
    }

    void query()
    {
        const std::string text = m_search->text();
        if (!m_installedOnly && text.size() < 2) {
            clearResults();
            m_status->setText(tr("Type at least two characters to search."));
            return;
        }
        if (m_installedOnly && m_cacheLoaded) {
            present(applyFilters(m_cache, text));
            return;
        }
        if (m_runner && m_runner->isRunning())
            return;
        m_activeQuery = text;
        if (!m_runner) m_runner = std::make_unique<CommandRunner>(m_aur ? 3 : 2);
        m_runner->onFinished = [this](const std::string& output, const std::string& error, bool ok) {
            const std::string used = m_activeQuery;
            if (!ok) {
                clearResults();
                m_status->setText(error.empty() ? tr("The query failed.") : error);
            } else if (m_installedOnly) {
                m_cache = appcenter::parseInstalled(output);
                m_cacheLoaded = true;
                present(applyFilters(m_cache, m_search->text()));
            } else {
                present(appcenter::parseSearch(output, m_aur));
            }
            if (m_search->text() != used)
                m_debounce->start(std::chrono::milliseconds(0));
        };
        if (m_installedOnly) {
            m_runner->run("/usr/local/lib/cutefish-extras/run-install.sh", {"list-installed"});
        } else if (m_aur) {
            m_runner->run("/usr/local/lib/cutefish-extras/run-install.sh", {"search-aur", text});
        } else {
            m_runner->run("/usr/bin/sudo", {"-n", "/usr/local/lib/cutefish-extras/pacman-wrapper.sh", "search", text});
        }
    }

    void present(std::vector<appcenter::Package> packages)
    {
        m_packages = std::move(packages);
        m_status->setText(std::to_string(m_packages.size()) + " " + tr("packages"));
        m_list->setRowCount(m_packages.size());
        m_list->reload();
    }

    SettingsWindow& m_window;
    std::string m_title;
    bool m_aur = false;
    bool m_installedOnly = false;
    bool m_loaded = false;
    bool m_cacheLoaded = false;
    std::string m_activeQuery;
    std::string m_activeFilter = "all";
    std::vector<std::string> m_filterKeys = {"all"};
    std::vector<appcenter::Package> m_cache;
    std::vector<appcenter::Package> m_packages;
    SearchField* m_search = nullptr;
    SegmentedControl* m_filterBar = nullptr;
    ListView* m_list = nullptr;
    Label* m_status = nullptr;
    std::unique_ptr<CommandRunner> m_runner;
    std::unique_ptr<base::Timer> m_debounce;
};

// ─── Updates tab: official Arch (checkupdates), AUR (yay -Qua) & npm CLIs ───
class UpdateRow : public ListRow
{
public:
    explicit UpdateRow(SettingsWindow& window)
        : m_window(window)
    {
        setInteractive(false);
        setMinimumRowHeight(metrics::twoLineRowHeight);
        auto texts = addContent<ColumnLayout>();
        texts->setSpacing(metrics::textSpacing);
        texts->setLayoutHints({.fillWidth = true, .verticalAlignment = Alignment::Center});
        m_name = texts->addChild<Label>();
        m_name->setElide(Label::Elide::Right);
        m_name->setLayoutHints({.fillWidth = true});
        m_detail = texts->addChild<Label>();
        m_detail->setElide(Label::Elide::Right);
        m_detail->setLayoutHints({.fillWidth = true});

        m_button = addContent<Button>();
        m_button->setText(tr("Update"));
        m_button->setLayoutHints({.preferredWidth = 108, .maximumWidth = 108});
        m_button->onClicked = [this] { run(); };
    }

    void setUpdate(const appcenter::UpdateItem& item, std::function<void()> onDone)
    {
        m_item = item;
        m_onDone = std::move(onDone);
        m_name->setText(item.name);
        m_detail->setText(item.oldVersion + "  →  " + item.newVersion + "  ·  " + item.source);
        m_button->setText(tr("Update"));
        m_button->setEnabled(true);
    }

private:
    void run()
    {
        if (m_dialogOpen) return;
        m_dialogOpen = true;
        m_button->setEnabled(false);
        m_dialog.reset();
        const std::string title = (m_item.source == "pacman")
            ? std::string(tr("System Update"))
            : m_item.name;
        m_dialog = std::make_unique<InstallDialog>(m_window, title);
        m_dialog->onClosed = [this] { m_dialogOpen = false; };
        std::vector<std::string> args;
        if (m_item.source == "aur")
            args = {"update-aur", m_item.name};
        else if (m_item.source == "npm")
            args = {"update-npm", m_item.name};
        else if (m_item.source == "android")
            args = {"update-android", m_item.name};
        else if (m_item.source == "windows")
            args = {"update-windows", m_item.name};
        else
            args = {"system-update"}; // Never partial-upgrade Arch official packages
        m_dialog->run("/usr/local/lib/cutefish-extras/run-install.sh", args, m_button,
                      [this](bool ok) {
                          m_dialogOpen = false;
                          if (ok && m_onDone) m_onDone();
                      });
    }

    SettingsWindow& m_window;
    appcenter::UpdateItem m_item;
    Label* m_name = nullptr;
    Label* m_detail = nullptr;
    Button* m_button = nullptr;
    bool m_dialogOpen = false;
    std::function<void()> m_onDone;
    std::unique_ptr<InstallDialog> m_dialog;
};

class UpdatesTab : public ColumnLayout
{
public:
    explicit UpdatesTab(SettingsWindow& window)
        : m_window(window)
    {
        setSpacing(metrics::xs);

        auto* bar = addChild<Row>();
        bar->setSpacing(metrics::xs);
        bar->setLayoutHints({.fillWidth = true});

        m_status = bar->addChild<Label>(tr("Checking for updates…"));
        m_status->setLayoutHints({.fillWidth = true, .verticalAlignment = Alignment::Center});

        m_checkBtn = bar->addChild<Button>();
        m_checkBtn->setText(tr("Check now"));
        m_checkBtn->setLayoutHints({.preferredWidth = 128, .maximumWidth = 148});
        m_checkBtn->onClicked = [this] { check(); };

        m_updateAllBtn = bar->addChild<Button>();
        m_updateAllBtn->setText(tr("Update all"));
        m_updateAllBtn->setEnabled(false);
        m_updateAllBtn->setLayoutHints({.preferredWidth = 128, .maximumWidth = 148});
        m_updateAllBtn->onClicked = [this] { updateAll(); };

        m_list = addChild<ListView>();
        m_list->setLayoutHints({.fillWidth = true, .fillHeight = true, .preferredHeight = 520});
        m_list->setRowHeight(metrics::twoLineRowHeight);
        m_list->setSpacing(0);
        m_list->createItem = [this] { return std::make_unique<UpdateRow>(m_window); };
        m_list->bindItem = [this](View* item, size_t row) {
            if (row < m_updates.size()) {
                static_cast<UpdateRow*>(item)->setUpdate(m_updates[row], [this] { check(); });
            }
        };
    }

    void check()
    {
        if (m_runner && m_runner->isRunning())
            return;
        m_checkBtn->setEnabled(false);
        m_status->setText(tr("Checking for updates…"));
        if (!m_runner)
            m_runner = std::make_unique<CommandRunner>(2);
        m_runner->onFinished = [this](const std::string& output, const std::string&, bool) {
            m_checkBtn->setEnabled(true);
            m_updates = appcenter::parseUpdates(output);
            m_list->setRowCount(m_updates.size());
            m_list->reload();
            m_updateAllBtn->setEnabled(!m_updates.empty());

            if (m_updates.empty()) {
                m_status->setText(std::string("✅  ") + tr("Everything is up to date"));
            } else {
                m_status->setText(std::string("⬆  ") + std::to_string(m_updates.size()) + " " + tr("updates available"));
            }

            if (onUpdatesChanged) {
                std::unordered_map<std::string, std::string> map;
                for (const auto& u : m_updates)
                    map[u.name] = u.oldVersion + " → " + u.newVersion;
                onUpdatesChanged(std::move(map));
            }
        };
        m_runner->run("/usr/local/lib/cutefish-extras/run-install.sh", {"check-updates"});
    }

    std::function<void(std::unordered_map<std::string, std::string>)> onUpdatesChanged;

private:
    void updateAll()
    {
        if (m_dialogOpen || m_updates.empty()) return;
        m_dialogOpen = true;
        m_updateAllBtn->setEnabled(false);
        m_dialog.reset();
        m_dialog = std::make_unique<InstallDialog>(m_window, tr("System Update"));
        m_dialog->onClosed = [this] {
            m_dialogOpen = false;
            m_updateAllBtn->setEnabled(!m_updates.empty());
        };
        m_dialog->run("/usr/local/lib/cutefish-extras/run-install.sh", {"system-update"},
                      m_updateAllBtn, [this](bool) {
                          m_dialogOpen = false;
                          check();
                      });
    }

    SettingsWindow& m_window;
    Label* m_status = nullptr;
    Button* m_checkBtn = nullptr;
    Button* m_updateAllBtn = nullptr;
    ListView* m_list = nullptr;
    std::vector<appcenter::UpdateItem> m_updates;
    std::unique_ptr<CommandRunner> m_runner;
    bool m_dialogOpen = false;
    std::unique_ptr<InstallDialog> m_dialog;
};

} // namespace

// Destructor defined here so the compiler sees the complete InstalledChecker & CatalogSyncer types.
AppCenterPage::~AppCenterPage() = default;

AppCenterPage::AppCenterPage(SettingsWindow& window)
    : Page(window, tr("App Center"))
    , m_window(window)
{
    m_tabBar = content()->addChild<TabBar>(std::vector<std::string>{
        tr("Apps"), tr("Updates"), tr("Installed"), tr("Pacman"), tr("AUR")});
    m_tabBar->setLayoutHints({.fillWidth = true});
    m_tabBar->onCurrentChanged = [this](int index) {
        showTab(index);
        if (index == 0)
            refreshCurated();
        if (auto* tab = dynamic_cast<PackageTab*>(m_tabs[index]))
            tab->activate();
    };

    auto* curated = content()->addChild<ColumnLayout>();
    curated->setLayoutHints({.fillWidth = true});
    m_curated = curated;
    m_tabs[0] = curated;

    m_updateBanner = curated->addChild<Label>();
    m_updateBanner->setLayoutHints({.fillWidth = true});
    m_updateBanner->setVisible(false);

    auto* updatesTab = content()->addChild<UpdatesTab>(window);
    updatesTab->onUpdatesChanged = [this](std::unordered_map<std::string, std::string> updates) {
        onUpdatesAvailable(std::move(updates));
    };
    m_tabs[1] = updatesTab;
    m_tabs[2] = content()->addChild<PackageTab>(window, tr("Installed"), false, true);
    m_tabs[3] = content()->addChild<PackageTab>(window, tr("Pacman"), false, false);
    m_tabs[4] = content()->addChild<PackageTab>(window, tr("AUR"), true, false);

    buildCurated();

    showTab(0);
    m_tabBar->setCurrentIndex(0);

    // Launch async background checks: installed state, remote catalog sync, and available updates
    refreshCurated();
    syncCatalog();
    updatesTab->check();
}

void AppCenterPage::buildCurated()
{
    auto* curated = static_cast<ColumnLayout*>(m_curated);
    for (View* section : m_curatedSections)
        curated->takeChild(section);
    m_curatedSections.clear();
    m_curatedEntries.clear();
    m_gatedCategories.clear();

    m_loadedCatalogText = readCatalogText();
    const auto categories = parseCategories(m_loadedCatalogText);

    auto* updatesTab = dynamic_cast<UpdatesTab*>(m_tabs[1]);
    for (const auto& category : categories) {
        auto* section = curated->addChild<Section>(category.name.get());
        m_curatedSections.push_back(section);

        const bool isGated = !category.requiresKey.empty();
        GatedCategory gated;
        if (isGated) {
            gated.requiresKey = category.requiresKey;
            std::string noticeText = category.requiresMessage.get();
            if (noticeText.empty())
                noticeText = tr("Install the required runtime above before installing apps in this category.");
            auto* notice = section->addChild<Footnote>(std::string("⚠  ") + noticeText);
            notice->setLayoutHints({.fillWidth = true});
            gated.notice = notice;
        }

        auto* card = section->addChild<Card>(Card::Style::List);
        for (const auto& app : category.apps) {
            auto* row = card->addChild<CuratedRow>(
                m_window, app, false,
                [updatesTab] { if (updatesTab) updatesTab->check(); },
                [this] { refreshCurated(); });
            if (isGated) {
                row->setLocked(true);
                gated.setLockedCallbacks.push_back([row](bool locked) { row->setLocked(locked); });
            }
            CuratedEntry entry;
            entry.key = app.key;
            entry.source = app.source;
            entry.package = app.package;
            entry.setInstalled = [row](bool installed) { row->syncInstalled(installed); };
            entry.setUpdate = [row](const std::string& ver) { row->setUpdateInfo(ver); };
            if (!app.package.empty()) {
                auto it = m_pendingUpdates.find(app.package);
                if (it != m_pendingUpdates.end())
                    row->setUpdateInfo(it->second);
            }
            m_curatedEntries.push_back(std::move(entry));
        }

        if (isGated)
            m_gatedCategories.push_back(std::move(gated));
    }
}

void AppCenterPage::syncCatalog()
{
    if (!m_catalogSyncer)
        m_catalogSyncer = std::make_unique<CatalogSyncer>();
    m_catalogSyncer->onUpdated = [this] {
        const std::string fresh = readCatalogText();
        if (!fresh.empty() && fresh != m_loadedCatalogText) {
            buildCurated();
            refreshCurated();
        }
    };
    m_catalogSyncer->sync();
}

void AppCenterPage::onUpdatesAvailable(std::unordered_map<std::string, std::string> updates)
{
    m_pendingUpdates = std::move(updates);
    updateTabLabels(m_pendingUpdates.size());

    if (m_updateBanner) {
        if (m_pendingUpdates.empty()) {
            m_updateBanner->setVisible(false);
        } else {
            m_updateBanner->setText(
                std::string("⬆  ") + std::to_string(m_pendingUpdates.size()) + " "
                + tr("updates available — open the Updates tab to install"));
            m_updateBanner->setVisible(true);
        }
    }

    for (const auto& entry : m_curatedEntries) {
        if (entry.package.empty()) continue;
        auto it = m_pendingUpdates.find(entry.package);
        entry.setUpdate(it != m_pendingUpdates.end() ? it->second : std::string());
    }
}

void AppCenterPage::updateTabLabels(size_t updateCount)
{
    if (!m_tabBar) return;
    const int current = m_tabBar->currentIndex();
    std::string updatesLabel = tr("Updates");
    if (updateCount > 0)
        updatesLabel += " (" + std::to_string(updateCount) + ")";
    m_tabBar->setItems({tr("Apps"), updatesLabel, tr("Installed"), tr("Pacman"), tr("AUR")});
    m_tabBar->setCurrentIndex(current, false);
}

void AppCenterPage::refreshCurated()
{
    if (!m_checker)
        m_checker = std::make_unique<InstalledChecker>();

    std::vector<std::pair<std::string, std::string>> checks;
    checks.reserve(m_curatedEntries.size());
    for (const auto& entry : m_curatedEntries)
        checks.push_back({entry.key, checkCommand(entry.key, entry.source, entry.package)});

    m_checker->onResults = [this](std::unordered_set<std::string> installed) {
        for (const auto& entry : m_curatedEntries) {
            bool isInstalled = installed.count(entry.key) != 0;
            entry.setInstalled(isInstalled);
        }
        for (auto& gated : m_gatedCategories) {
            const bool unlocked = installed.count(gated.requiresKey) != 0;
            if (gated.notice)
                gated.notice->setVisible(!unlocked);
            for (auto& setLocked : gated.setLockedCallbacks)
                setLocked(!unlocked);
        }
    };
    m_checker->check(checks);
}

void AppCenterPage::showTab(int index)
{
    for (int i = 0; i < 5; ++i) {
        if (!m_tabs[i]) continue;
        m_tabs[i]->setVisible(i == index);
    }
}

static const PageRegistration registration(
        "appcenter",
        [](SettingsWindow& window) -> std::unique_ptr<Page> {
            return std::make_unique<AppCenterPage>(window);
        });

} // namespace settings

// SPDX-FileCopyrightText: 2026 Reion Wong <reionwong@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <array>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "window/page.h"

namespace cutefish::ui {
class Label;
class TabBar;
class View;
}

namespace settings {

class InstalledChecker;
class CatalogSyncer;

// Curated apps (remote cache-first catalog), updates, installed packages,
// pacman search and AUR search in one page.
class AppCenterPage : public Page
{
public:
    explicit AppCenterPage(SettingsWindow& window);
    ~AppCenterPage();

private:
    void showTab(int index);
    void buildCurated();
    void refreshCurated();
    void syncCatalog();
    void onUpdatesAvailable(std::unordered_map<std::string, std::string> updates);
    void updateTabLabels(size_t updateCount);

    SettingsWindow& m_window;
    cutefish::ui::TabBar* m_tabBar = nullptr;
    cutefish::ui::View* m_curated = nullptr;
    cutefish::ui::Label* m_updateBanner = nullptr;
    std::vector<cutefish::ui::View*> m_curatedSections;
    std::array<cutefish::ui::View*, 5> m_tabs{};

    struct CuratedEntry {
        std::string key;
        std::string source;
        std::string package;
        std::function<void(bool)> setInstalled;
        std::function<void(const std::string&)> setUpdate;
    };
    struct GatedCategory {
        std::string requiresKey;
        cutefish::ui::View* notice = nullptr;
        std::vector<std::function<void(bool)>> setLockedCallbacks;
    };
    std::vector<CuratedEntry> m_curatedEntries;
    std::vector<GatedCategory> m_gatedCategories;
    std::unordered_map<std::string, std::string> m_pendingUpdates;
    std::unique_ptr<InstalledChecker> m_checker;
    std::unique_ptr<CatalogSyncer> m_catalogSyncer;
    std::string m_loadedCatalogText;
};

} // namespace settings

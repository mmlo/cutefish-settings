// SPDX-FileCopyrightText: 2026 Reion Wong <reionwong@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <string>
#include <vector>

namespace settings::appcenter {

struct Package {
    std::string name;
    std::string version;
    std::string repository;
    std::string description;
    bool installed = false;
    std::string id; // Real identifier for uninstall (e.g. Android pkgId or Windows appId; defaults to name)
};

struct UpdateItem {
    std::string name;
    std::string oldVersion;
    std::string newVersion;
    std::string source; // "pacman", "aur", "npm"
};

// Parses `pacman -Q` output ("name version").
std::vector<Package> parseInstalled(const std::string& output);

// Parses `pacman -Ss` / `yay -Ss` output:
//   repo/name version
//       Description
std::vector<Package> parseSearch(const std::string& output, bool aur);

// Parses `run-install.sh check-updates` output ("source\tname\told\tnew").
std::vector<UpdateItem> parseUpdates(const std::string& output);

// Filters by a substring on name or description.
std::vector<Package> filter(const std::vector<Package>& packages, const std::string& query);

} // namespace settings::appcenter

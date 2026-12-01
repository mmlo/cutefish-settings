// SPDX-FileCopyrightText: 2026 Reion Wong <reionwong@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#include "packages.h"

#include <algorithm>
#include <cctype>

namespace settings::appcenter {

namespace {

std::vector<std::string> lines(const std::string& text)
{
    std::vector<std::string> result;
    size_t start = 0;
    while (start <= text.size()) {
        size_t end = text.find('\n', start);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(start, end - start);
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        result.push_back(line);
        if (end == text.size()) break;
        start = end + 1;
    }
    return result;
}

std::string trim(std::string value)
{
    const auto first = value.find_first_not_of(" \t");
    if (first == std::string::npos) return {};
    const auto last = value.find_last_not_of(" \t");
    return value.substr(first, last - first + 1);
}

} // namespace

std::vector<Package> parseInstalled(const std::string& output)
{
    std::vector<Package> result;
    for (const std::string& line : lines(output)) {
        if (line.empty()) continue;
        // New unified format from run-install.sh list-installed:
        //   source\tid\tversion\tdisplay_name
        const size_t t1 = line.find('\t');
        if (t1 != std::string::npos) {
            const size_t t2 = line.find('\t', t1 + 1);
            const size_t t3 = (t2 != std::string::npos) ? line.find('\t', t2 + 1) : std::string::npos;
            if (t2 != std::string::npos) {
                const std::string src = trim(line.substr(0, t1));
                const std::string id = trim(line.substr(t1 + 1, t2 - t1 - 1));
                const std::string ver = (t3 != std::string::npos)
                    ? trim(line.substr(t2 + 1, t3 - t2 - 1))
                    : trim(line.substr(t2 + 1));
                const std::string display = (t3 != std::string::npos) ? trim(line.substr(t3 + 1)) : id;
                if (!id.empty()) {
                    Package pkg;
                    pkg.name = display.empty() ? id : display;
                    pkg.version = ver;
                    pkg.repository = (src == "android") ? "android"
                                   : (src == "windows") ? "windows"
                                                        : "installed";
                    pkg.description = (src == "android") ? id
                                    : (src == "windows") ? "Windows (Wine)"
                                                         : std::string();
                    pkg.installed = true;
                    pkg.id = id;
                    result.push_back(std::move(pkg));
                }
                continue;
            }
        }
        // Fallback: plain `pacman -Q` ("name version")
        const size_t space = line.find(' ');
        if (space == std::string::npos || space == 0) continue;
        const std::string name = line.substr(0, space);
        result.push_back({name, line.substr(space + 1), "installed", {}, true, name});
    }
    auto rank = [](const std::string& repo) -> int {
        if (repo == "android") return 0;
        if (repo == "windows") return 1;
        return 2;
    };
    std::sort(result.begin(), result.end(), [&](const Package& a, const Package& b) {
        const int ra = rank(a.repository);
        const int rb = rank(b.repository);
        if (ra != rb) return ra < rb;
        return a.name < b.name;
    });
    return result;
}

std::vector<Package> parseSearch(const std::string& output, bool aur)
{
    constexpr size_t kParseLimit = 1000;
    std::vector<Package> result;
    result.reserve(std::min<size_t>(kParseLimit, output.size() / 80 + 1));
    const auto list = lines(output);
    for (size_t i = 0; i < list.size(); ++i) {
        const std::string& line = list[i];
        if (line.empty() || line.front() == ' ' || line.front() == '\t')
            continue;
        const size_t slash = line.find('/');
        if (slash == std::string::npos) continue;
        const std::string repository = line.substr(0, slash);
        const std::string rest = line.substr(slash + 1);
        const size_t space = rest.find(' ');
        if (space == std::string::npos || space == 0) continue;
        Package package;
        package.name = rest.substr(0, space);
        package.version = rest.substr(space + 1);
        // yay / pacman mark the installed state with [installed] (or localized [instalado]).
        package.installed = package.version.find("[installed]") != std::string::npos
                         || package.version.find("[instalado]") != std::string::npos;
        const size_t bracket = package.version.find(" [");
        if (bracket != std::string::npos)
            package.version = trim(package.version.substr(0, bracket));
        package.repository = aur ? "aur" : repository;
        if (i + 1 < list.size()) {
            const std::string& next = list[i + 1];
            if (!next.empty() && (next.front() == ' ' || next.front() == '\t'))
                package.description = trim(next);
        }
        result.push_back(std::move(package));
        if (result.size() >= kParseLimit) break;
    }
    std::sort(result.begin(), result.end(), [](const Package& a, const Package& b) {
        return a.name < b.name;
    });
    return result;
}

std::vector<UpdateItem> parseUpdates(const std::string& output)
{
    std::vector<UpdateItem> result;
    for (const std::string& line : lines(output)) {
        const size_t t1 = line.find('\t');
        if (t1 == std::string::npos) continue;
        const size_t t2 = line.find('\t', t1 + 1);
        if (t2 == std::string::npos) continue;
        const size_t t3 = line.find('\t', t2 + 1);
        if (t3 == std::string::npos) continue;
        UpdateItem item;
        item.source = trim(line.substr(0, t1));
        item.name = trim(line.substr(t1 + 1, t2 - t1 - 1));
        item.oldVersion = trim(line.substr(t2 + 1, t3 - t2 - 1));
        item.newVersion = trim(line.substr(t3 + 1));
        if (!item.name.empty() && !item.source.empty())
            result.push_back(std::move(item));
    }
    std::sort(result.begin(), result.end(), [](const UpdateItem& a, const UpdateItem& b) {
        if (a.source != b.source) return a.source < b.source;
        return a.name < b.name;
    });
    return result;
}

std::vector<Package> filter(const std::vector<Package>& packages, const std::string& query)
{
    if (query.empty()) return packages;
    std::string needle = query;
    std::transform(needle.begin(), needle.end(), needle.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    std::vector<Package> result;
    for (const Package& package : packages) {
        std::string haystack = package.name + " " + package.description;
        std::transform(haystack.begin(), haystack.end(), haystack.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        if (haystack.find(needle) != std::string::npos)
            result.push_back(package);
    }
    return result;
}

} // namespace settings::appcenter

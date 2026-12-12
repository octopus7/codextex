#include "core/AppSettings.hpp"

#include <Windows.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <system_error>

namespace codextex {
namespace {

std::string PathToUtf8(const std::filesystem::path& path) {
    const auto value = path.u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

std::filesystem::path PathFromUtf8(const std::string& value) {
    const std::u8string utf8(reinterpret_cast<const char8_t*>(value.data()), value.size());
    return std::filesystem::path(utf8);
}

} // namespace

bool HasRecentPrimaryAssetPair(const CodexRequestSettings& settings) noexcept {
    return !settings.recentObjPath.empty() &&
        (!settings.recentTexturePath.empty() || settings.recentSurfaceIndex >= 0);
}

void AddImageGenPromptToHistory(CodexRequestSettings& settings,
                                const std::string_view prompt) {
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    AddImageGenPromptToHistory(settings, prompt, now);
}

void AddImageGenPromptToHistory(CodexRequestSettings& settings,
                                const std::string_view prompt,
                                const std::int64_t usedAtUnixSeconds) {
    if (prompt.empty()) return;
    constexpr std::size_t kMaximumEntries = 50;
    auto& history = settings.imageGenPromptHistory;
    std::erase_if(history, [prompt](const ImageGenPromptHistoryEntry& entry) {
        return entry.prompt == prompt;
    });
    history.insert(history.begin(), {std::string(prompt), usedAtUnixSeconds});
    if (history.size() > kMaximumEntries) history.resize(kMaximumEntries);
}

std::string FormatPromptHistoryAge(const std::int64_t lastUsedUnixSeconds,
                                   const std::int64_t nowUnixSeconds) {
    const std::int64_t elapsed = std::max<std::int64_t>(0, nowUnixSeconds - lastUsedUnixSeconds);
    constexpr std::int64_t minute = 60;
    constexpr std::int64_t hour = 60 * minute;
    constexpr std::int64_t day = 24 * hour;
    constexpr std::int64_t week = 7 * day;
    constexpr std::int64_t month = 30 * day;
    constexpr std::int64_t year = 365 * day;
    if (elapsed < minute) return "now";
    if (elapsed < hour) return std::to_string(elapsed / minute) + "m";
    if (elapsed < day) return std::to_string(elapsed / hour) + "h";
    if (elapsed < week) return std::to_string(elapsed / day) + "d";
    if (elapsed < month) return std::to_string(elapsed / week) + "w";
    if (elapsed < year) return std::to_string(elapsed / month) + "mo";
    return std::to_string(elapsed / year) + "y";
}

float EstimateImageGenProgress(const double elapsedSeconds,
                               const std::int64_t lastDurationSeconds) noexcept {
    constexpr double defaultDurationSeconds = 300.0;
    const double expected = lastDurationSeconds > 0
        ? static_cast<double>(lastDurationSeconds) : defaultDurationSeconds;
    const double ratio = std::max(elapsedSeconds, 0.0) / expected;
    if (ratio <= 1.0) return static_cast<float>(ratio * 0.9);
    const double overtime = 0.9 + 0.09 * (1.0 - std::exp(-(ratio - 1.0)));
    return static_cast<float>(std::min(overtime, 0.99));
}

std::string FormatImageGenDuration(const std::int64_t durationSeconds) {
    const std::int64_t clamped = std::max<std::int64_t>(durationSeconds, 0);
    const std::int64_t minutes = clamped / 60;
    const std::int64_t seconds = clamped % 60;
    return std::to_string(minutes) + ":" + (seconds < 10 ? "0" : "") +
        std::to_string(seconds);
}

bool LoadCodexRequestSettings(const std::filesystem::path& path,
                              CodexRequestSettings& settings,
                              bool& loadedFromDisk,
                              std::string& error) {
    settings = {};
    loadedFromDisk = false;
    error.clear();

    std::error_code fileError;
    if (!std::filesystem::exists(path, fileError)) {
        if (fileError) error = "Could not inspect CodexTex.settings.json.";
        return !fileError;
    }

    try {
        std::ifstream stream(path, std::ios::binary);
        if (!stream) {
            error = "Could not open CodexTex.settings.json.";
            return false;
        }
        const nlohmann::json document = nlohmann::json::parse(stream);
        const auto& codex = document.at("codex");
        const std::string model = codex.at("model").get<std::string>();
        const std::string effort = codex.at("reasoningEffort").get<std::string>();
        if (model.empty() || effort.empty()) {
            error = "CodexTex.settings.json contains an empty model or reasoning effort.";
            return false;
        }
        settings.model = model;
        settings.reasoningEffort = effort;
        if (const auto ui = document.find("ui"); ui != document.end() && ui->is_object()) {
            if (const auto language = ui->find("language");
                language != ui->end() && language->is_string()) {
                settings.language = language->get<std::string>();
            }
        }
        if (const auto recent = document.find("recentPrimaryAssets");
            recent != document.end() && recent->is_object()) {
            const auto obj = recent->find("obj");
            const auto texture = recent->find("texture");
            const auto surface = recent->find("surface");
            if (surface != recent->end() && surface->is_number_integer()) {
                const auto index = surface->get<std::int64_t>();
                if (index >= 0 && index < 100'000) {
                    settings.recentSurfaceIndex = index;
                    if (const auto name = recent->find("surfaceName");
                        name != recent->end() && name->is_string())
                        settings.recentSurfaceName = name->get<std::string>();
                    if (const auto group = recent->find("group"); group != recent->end() && group->is_array() &&
                        group->size() <= 100'000 && std::all_of(group->begin(), group->end(),
                            [](const auto& item) { return item.is_string(); }))
                        settings.recentGroup = group->get<std::vector<std::string>>();
                }
            }
            if (obj != recent->end() && obj->is_string() &&
                texture != recent->end() && texture->is_string()) {
                const std::string objPath = obj->get<std::string>();
                const std::string texturePath = texture->get<std::string>();
                if (!objPath.empty() && (!texturePath.empty() || settings.recentSurfaceIndex >= 0)) {
                    settings.recentObjPath = PathFromUtf8(objPath);
                    settings.recentTexturePath = PathFromUtf8(texturePath);
                }
            }
        }
        if (const auto imageGen = document.find("imageGen");
            imageGen != document.end() && imageGen->is_object()) {
            if (const auto duration = imageGen->find("lastDurationSeconds");
                duration != imageGen->end() && duration->is_number_integer()) {
                settings.lastImageGenDurationSeconds = std::clamp<std::int64_t>(
                    duration->get<std::int64_t>(), 0, 24 * 60 * 60);
            }
            if (const auto history = imageGen->find("promptHistory");
                history != imageGen->end() && history->is_array()) {
                const auto loadedAt = std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count();
                for (auto item = history->rbegin(); item != history->rend(); ++item) {
                    if (item->is_string()) {
                        AddImageGenPromptToHistory(settings, item->get<std::string>(), loadedAt);
                    } else if (item->is_object()) {
                        const auto prompt = item->find("prompt");
                        const auto lastUsed = item->find("lastUsedUnixSeconds");
                        if (prompt != item->end() && prompt->is_string() &&
                            lastUsed != item->end() && lastUsed->is_number_integer()) {
                            AddImageGenPromptToHistory(settings, prompt->get<std::string>(),
                                                       lastUsed->get<std::int64_t>());
                        }
                    }
                }
            }
        }
        loadedFromDisk = true;
        return true;
    } catch (const std::exception& exception) {
        error = std::string("Could not read CodexTex.settings.json: ") + exception.what();
        return false;
    }
}

bool SaveCodexRequestSettings(const std::filesystem::path& path,
                              const CodexRequestSettings& settings,
                              std::string& error) {
    error.clear();
    if (path.empty()) {
        error = "Could not locate the executable directory for Codex settings.";
        return false;
    }
    if (settings.model.empty() || settings.reasoningEffort.empty()) {
        error = "The Codex model settings are incomplete.";
        return false;
    }

    const std::filesystem::path temporary = path.wstring() + L".tmp";
    try {
        nlohmann::json document = {
            {"codex", {{"model", settings.model},
                       {"reasoningEffort", settings.reasoningEffort}}},
            {"ui", {{"language", settings.language}}},
        };
        if (HasRecentPrimaryAssetPair(settings)) {
            document["recentPrimaryAssets"] = {
                {"obj", PathToUtf8(settings.recentObjPath)},
                {"texture", PathToUtf8(settings.recentTexturePath)},
            };
            if (settings.recentSurfaceIndex >= 0) {
                document["recentPrimaryAssets"]["surface"] = settings.recentSurfaceIndex;
                document["recentPrimaryAssets"]["surfaceName"] = settings.recentSurfaceName;
                if (!settings.recentGroup.empty())
                    document["recentPrimaryAssets"]["group"] = settings.recentGroup;
            }
        }
        if (!settings.imageGenPromptHistory.empty()) {
            auto& promptHistory = document["imageGen"]["promptHistory"];
            promptHistory = nlohmann::json::array();
            for (const auto& entry : settings.imageGenPromptHistory) {
                promptHistory.push_back({
                    {"prompt", entry.prompt},
                    {"lastUsedUnixSeconds", entry.lastUsedUnixSeconds},
                });
            }
        }
        if (settings.lastImageGenDurationSeconds > 0) {
            document["imageGen"]["lastDurationSeconds"] =
                settings.lastImageGenDurationSeconds;
        }
        std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
        if (!stream) {
            error = "Could not create CodexTex.settings.json beside the executable.";
            return false;
        }
        stream << document.dump(2) << '\n';
        stream.close();
        if (!stream) {
            error = "Could not finish writing CodexTex.settings.json.";
            DeleteFileW(temporary.c_str());
            return false;
        }
    } catch (const std::exception& exception) {
        error = std::string("Could not write CodexTex.settings.json: ") + exception.what();
        DeleteFileW(temporary.c_str());
        return false;
    }

    if (!MoveFileExW(temporary.c_str(), path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        error = "Could not replace CodexTex.settings.json (Win32 error " +
            std::to_string(GetLastError()) + ").";
        DeleteFileW(temporary.c_str());
        return false;
    }
    return true;
}

} // namespace codextex

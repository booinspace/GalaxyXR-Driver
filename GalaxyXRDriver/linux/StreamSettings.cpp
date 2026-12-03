#include "../src/Config/SteamVRSettingsJournal.h"

#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#include <iostream>
#include <string_view>
#include <algorithm>

namespace {
using gxrsettings::Json;
namespace fs = std::filesystem;
constexpr auto kSection = "driver_vrlink";
constexpr std::string_view kKeys[] = {
    "encodeWidth", "streamFormatWidth", "targetBandwidth", "recommendedBandwidthMbit",
    "automaticBandwidth", "automaticStreamFormatWidth",
    "useSharpening", "sharpeningStrength", "10bit",
};

Json ReadObject(const fs::path& path)
{
    std::ifstream input(path, std::ios::binary);
    if (!input)
        throw std::runtime_error("Cannot read " + path.string());
    const std::string bytes((std::istreambuf_iterator<char>(input)), {});
    auto object = gxrjson::ParseLossless(bytes);
    if (!object.is_object())
        throw std::runtime_error("Expected an object in " + path.string());
    return object;
}

void ReplaceObject(const fs::path& path, const Json& object)
{
    const std::string bytes = gxrjson::DumpLossless(object, 2) + "\n";
    std::string temp = path.string() + ".XXXXXX";
    const int fd = mkstemp(temp.data());
    if (fd < 0)
        throw std::runtime_error("Cannot create temporary settings file");
    bool okay = true;
    size_t offset = 0;
    while (offset < bytes.size()) {
        const auto written = write(fd, bytes.data() + offset, bytes.size() - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) { okay = false; break; }
        offset += static_cast<size_t>(written);
    }
    if (okay) okay = fsync(fd) == 0;
    if (close(fd) != 0) okay = false;
    if (!okay || rename(temp.c_str(), path.c_str()) != 0) {
        unlink(temp.c_str());
        throw std::runtime_error("Cannot replace " + path.string());
    }
}

int Integer(const char* text, int minimum, int maximum)
{
    size_t parsed = 0;
    const std::string value(text);
    const int number = std::stoi(value, &parsed);
    if (parsed != value.size() || number < minimum || number > maximum)
        throw std::runtime_error("Stream setting is outside its supported range");
    return number;
}

void Edit(const fs::path& settingsPath, const fs::path& journalPath, const Json& changes)
{
    if (fs::is_symlink(settingsPath) || fs::is_symlink(journalPath))
        throw std::runtime_error("Cannot edit a linked settings or journal file");
    auto settings = ReadObject(settingsPath);
    auto journal = fs::exists(journalPath) ? ReadObject(journalPath)
        : Json{{"schema", 1}, {"driver", "GalaxyXRNative"},
               {"settingsPath", settingsPath.string()}, {"entries", Json::object()}};
    if (journal.at("schema") != 1 || journal.at("driver") != "GalaxyXRNative"
        || journal.at("settingsPath") != settingsPath.string()
        || !journal.at("entries").is_object())
        throw std::runtime_error("SteamVR settings and journal do not match");

    if (settings.contains(kSection) && !settings.at(kSection).is_object())
        throw std::runtime_error("Invalid Steam Link settings section");
    if (journal.at("entries").contains(kSection)) {
        const auto& entries = journal.at("entries").at(kSection);
        if (!entries.is_object()) throw std::runtime_error("Invalid stream journal");
        for (const auto& entry : entries.items()) {
            if (std::find(std::begin(kKeys), std::end(kKeys), entry.key()) == std::end(kKeys))
                throw std::runtime_error("Unknown stream journal entry");
            bool present = false;
            Json value;
            gxrsettings::PlanOwnedRestore(entry.value(), settings, kSection, entry.key(), present, value);
        }
    }
    if (changes.empty()) {
        if (!journal.at("entries").contains(kSection)) return;
        const auto entries = journal.at("entries").at(kSection);
        if (!entries.is_object()) throw std::runtime_error("Invalid stream journal");
        for (const auto& entry : entries.items()) {
            bool present = false;
            Json value;
            if (!gxrsettings::PlanOwnedRestore(entry.value(), settings, kSection, entry.key(), present, value))
                continue;
            if (present) settings[kSection][entry.key()] = value;
            else settings[kSection].erase(entry.key());
        }
        ReplaceObject(settingsPath, settings);
        fs::remove(journalPath);
        return;
    }

    auto updated = settings;
    for (const auto& change : changes.items()) {
        auto& entries = journal["entries"];
        if (entries.contains(kSection) && entries[kSection].contains(change.key())) {
            const auto& entry = entries[kSection][change.key()];
            const bool present = settings.contains(kSection) && settings[kSection].contains(change.key());
            const bool lastPresent = entry.at("lastPresent").get<bool>();
            // An explicit reapply after an outside edit starts ownership from that new baseline.
            if (present != lastPresent || (present && settings[kSection][change.key()] != entry.at("lastValue")))
                entries[kSection].erase(change.key());
        }
        gxrsettings::RecordChange(journal, settings, kSection, change.key(), true, change.value());
        updated[kSection][change.key()] = change.value();
    }
    ReplaceObject(journalPath, journal);
    ReplaceObject(settingsPath, updated);
}
}

int main(int argc, char** argv)
{
    try {
        if (argc < 4) throw std::runtime_error("Invalid stream settings arguments");
        const std::string action(argv[1]);
        Json changes = Json::object();
        if (argc == 7 && action == "apply") {
            const int bandwidth = Integer(argv[6], 1, 1000);
            changes = {{"encodeWidth", Integer(argv[4], 1, 16384)},
                       {"streamFormatWidth", Integer(argv[5], 1, 1536)},
                       {"targetBandwidth", bandwidth}, {"recommendedBandwidthMbit", bandwidth},
                       {"automaticBandwidth", false}, {"automaticStreamFormatWidth", false}};
        } else if (argc == 5 && action == "set") {
            changes = Json::parse(argv[4]);
            if (!changes.is_object() || changes.empty())
                throw std::runtime_error("Expected one or more stream settings");
            for (const auto& [key, value] : changes.items()) {
                if (key == "automaticBandwidth" || key == "automaticStreamFormatWidth" ||
                    key == "10bit" || key == "useSharpening") {
                    if (value.is_boolean()) continue;
                } else if (key == "sharpeningStrength") {
                    if (value.is_number() && value >= 0 && value <= 1) continue;
                } else {
                    int maximum = 0;
                    if (key == "encodeWidth") maximum = 16384;
                    if (key == "streamFormatWidth") maximum = 1536;
                    if (key == "targetBandwidth" || key == "recommendedBandwidthMbit") maximum = 1000;
                    if (value.is_number_integer() && value >= 1 && value <= maximum) continue;
                }
                throw std::runtime_error("Unsupported stream setting or value: " + key);
            }
        } else if (argc == 6 && action == "sharpen") {
            changes = {{"useSharpening", Integer(argv[4], 0, 1) != 0},
                       {"sharpeningStrength", Integer(argv[5], 0, 100) / 100.0}};
        } else if (argc != 4 || action != "restore") {
            throw std::runtime_error("Invalid stream settings action");
        }
        const auto requested = fs::path(argv[2]);
        const auto settings = fs::canonical(requested.parent_path()) / requested.filename();
        const auto journal = fs::path(argv[3]);
        Edit(settings, journal, changes);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

// SPDX-License-Identifier: GPL-3.0-or-later
// bbport (Lantern Engine S4-28 / S5-46, the switch registry, adapted): when libbbgpu loads, one line names the
// BB_* switches set in the environment with their kind, and one more names any BB_* variable the registry does
// not know (a typo, or a switch added without tools/check_switches.py --write). The registry is
// bbport_switches.inc, generated from tools/switches.tsv. Values are shown for bool/int/float switches only;
// strings (paths, server names, ids) show their length, and names that look like secrets show nothing.
// BB_SWITCHES_PRINT=0 turns the lines off. Nothing reads its switches through here: it only reports.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

extern char** environ;

namespace {

struct Known {
    const char* name;
    const char* kind;
};

constexpr Known kSwitches[] = {
#define BB_SWITCH(name, kind) {#name, #kind},
#include "bbport_switches.inc"
#undef BB_SWITCH
};

const Known* Find(std::string_view name) {
    for (const auto& known : kSwitches) {
        if (name == known.name) {
            return &known;
        }
    }
    return nullptr;
}

bool LooksSecret(std::string_view name) {
    for (const char* word : {"TOKEN", "SECRET", "PASSWORD", "PASS", "AUTH", "KEY", "CRED", "COOKIE", "NPID"}) {
        if (name.find(word) != std::string_view::npos) {
            return true;
        }
    }
    return false;
}

void PrintSwitches() {
    const char* off = std::getenv("BB_SWITCHES_PRINT");
    if ((off && off[0] == '0') || !environ) {
        return;
    }
    std::string set, unknown;
    unsigned count = 0;
    for (char** entry = environ; *entry; ++entry) {
        const std::string_view text{*entry};
        if (!text.starts_with("BB_")) {
            continue;
        }
        const size_t equals = text.find('=');
        if (equals == std::string_view::npos) {
            continue;
        }
        const std::string_view name = text.substr(0, equals), value = text.substr(equals + 1);
        const Known* known = Find(name);
        if (!known) {
            if (!unknown.empty()) {
                unknown += ", ";
            }
            unknown += name;
            continue;
        }
        ++count;
        if (!set.empty()) {
            set += ", ";
        }
        set += name;
        if (LooksSecret(name)) {
            set += " (set)";
        } else if (std::strcmp(known->kind, "string") == 0) {
            set += " (" + std::to_string(value.size()) + " chars)";
        } else if (value.size() <= 24) {
            set += "=";
            set += value;
        } else {
            set += " (long value)";
        }
    }
    std::printf("Switches: %u of %zu known BB_* switches set: %s\n", count, std::size(kSwitches),
                set.empty() ? "none" : set.c_str());
    if (!unknown.empty()) {
        std::printf("Switches: not in the registry (a typo? tools/switches.tsv): %s\n", unknown.c_str());
    }
    std::fflush(stdout);
}

struct PrintAtLoad {
    PrintAtLoad() { PrintSwitches(); }
} print_at_load;

} // namespace

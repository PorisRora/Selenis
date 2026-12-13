// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/game_inspection.hpp"
#include "startup_validation.hpp"
#include "selenis/psb_resource_probe.hpp"
#include "selenis/resource_file.hpp"
#include <algorithm>
#include <array>
#include <filesystem>
#include <stdexcept>

namespace selenis {
namespace {
using View = std::string_view;
using Tokens = std::vector<View>;

bool identifier(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}
bool ends(View s, View tail) {
    return s.size() >= tail.size() && s.substr(s.size() - tail.size()) == tail;
}
// Only quoted literal arguments and executable token sequences are evidence.
// Lua long strings/comments and escaped quotes cannot manufacture a match.
std::size_t long_bracket_end(View s, std::size_t at) {
    if (at >= s.size() || s[at] != '[') return at;
    auto end = at + 1;
    while (end < s.size() && s[end] == '=') ++end;
    if (end == s.size() || s[end] != '[') return at;
    const auto eq = end - at - 1;
    for (auto i = end + 1; i < s.size(); ++i) {
        if (s[i] != ']') continue;
        auto j = i + 1;
        while (j < s.size() && s[j] == '=') ++j;
        if (j < s.size() && s[j] == ']' && j - i - 1 == eq) return j + 1;
        i = j - 1;
    }
    return s.size();
}
Tokens tokens(View s) {
    Tokens out;
    for (std::size_t i = 0; i < s.size();) {
        const auto c = s[i];
        if (static_cast<unsigned char>(c) <= 32) { ++i; continue; }
        const auto start = i;
        if (s.substr(i, 2) == "--" || s.substr(i, 2) == "//") {
            i += 2;
            const auto end = long_bracket_end(s, i);
            if (end != i) i = end;
            else { i = s.find_first_of("\r\n", i); if (i == View::npos) break; }
            continue;
        }
        if (c == '\'' || c == '"') {
            ++i;
            while (i < s.size()) {
                const auto next = s[i++];
                if (next == c) break;
                if (next == '\\' && i < s.size()) ++i;
            }
        } else if (const auto end = long_bracket_end(s, i); end != i) {
            i = end;
        } else if (identifier(c)) {
            do { ++i; } while (i < s.size() && identifier(s[i]));
        } else {
            ++i;
            if (i < s.size() && ((c == '=' && s[i] == '=') || (c == '.' && s[i] == '.'))) ++i;
        }
        out.push_back(s.substr(start, i - start));
    }
    return out;
}
bool is_token(View actual, View expected) {
    if (actual == expected) return true;
    return expected.size() >= 2 && expected.front() == '\'' &&
           actual.size() == expected.size() && actual.front() == '"' && actual.back() == '"' &&
           actual.substr(1, actual.size()-2) == expected.substr(1, expected.size()-2);
}
std::size_t find(const Tokens& input, std::initializer_list<View> pattern, std::size_t start = 0) {
    if (start >= input.size()) return input.size();
    const auto pos = std::search(input.begin() + start, input.end(), pattern.begin(), pattern.end(), is_token);
    return static_cast<std::size_t>(pos - input.begin());
}
std::optional<std::string> small_script(const Resources& r, View name) {
    constexpr std::size_t limit = 2 * 1024 * 1024;
    auto stream = r.open(name);
    if (!stream || stream->size() > limit) return {};
    std::string data(static_cast<std::size_t>(stream->size()), '\0');
    for (std::size_t at = 0; at < data.size();) {
        auto count = std::min(stream->max_read_bytes(), data.size() - at);
        const auto read = stream->read_at(at, data.data()+at, count);
        if (read != count) throw std::runtime_error("Incomplete startup script");
        at += read;
    }
    return data;
}
bool platform_table(const Tokens& t) {
    return find(t, {"local","gos","=","game",".","os"}) < t.size() &&
           find(t, {"'list_'","..","gos"}) < t.size() &&
           find(t, {":","include","(","'system/table/'","..","name","..","'.tbl'",")"}) < t.size();
}
View literal_os(View token) {
    if (is_token(token,"'windows'")) return "forced_windows";
    if (is_token(token,"'android'")) return "forced_android";
    return {};
}
View script_mode(const Tokens& t, const Resources& r) {
    const auto before = find(t, {"local","gos","=","game",".","os"});
    const auto first = find(t, {"game",".","os","="});
    if (first + 4 >= before) return {};
    const auto rhs = t[first+4];
    View mode = literal_os(rhs);
    if (mode.empty()) {
        if (rhs.empty() || !identifier(rhs.front())) return {};
        const auto helper = find(t, {rhs,"=","get_artemis","(","'os'",")"});
        const auto variable = find(t, {rhs,"=","e",":","var","(","'t.os'",")"});
        const bool system_query = find(t, {"[","'system'","]","=","'os'"}) < first ||
                                  find(t, {"system","=","'os'"}) < first;
        if (helper >= first && !(variable < first && system_query)) return {};
        mode = "dynamic";
    }
    for (auto pos = find(t, {"game",".","os","="}, first+5); pos < before;
         pos = find(t, {"game",".","os","="}, pos+5)) {
        if (pos+4 >= before) return {};
        if (literal_os(t[pos+4]) == mode) continue;
        // This framework optionally reads a developer override. If its
        // value cannot be established statically, leave the game launchable.
        const auto path = find(t, {"=","'debug/lua/index.lua'"});
        if (t[pos+4] != "d" || path == 0 || path >= pos ||
            find(t, {"d","=","deb","and","deb",".","fake"},first+5) >= pos ||
            find(t, {"if","e",":","isFileExists","(",t[path-1],")","then"},first+5) >= pos ||
            find(t, {"e",":","include","(",t[path-1],")"},first+5) >= pos) return {};
        if (!r.contains("debug/lua/index.lua")) continue;
        auto script = small_script(r,"debug/lua/index.lua");
        if (!script) return {};
        const auto dbg = tokens(*script);
        const auto value = find(dbg, {"fake","="});
        if (value == dbg.size()) return {};
        if (value+2 >= dbg.size() || find(dbg, {"fake","="},value+2) != dbg.size()) return {};
        if (dbg[value+2] == "false" || dbg[value+2] == "nil") continue;
        mode = literal_os(dbg[value+2]);
        if (mode.empty()) return {};
    }
    return mode;
}
bool inspection_psb(const Resources& resources, View name) {
    if (!psb_resource_name(name)) return false;
    auto stream = resources.open(name);
    if (!stream) return false;
    if (stream->size()) return supported_psb_resource_header(*stream);
    stream.reset();

    // SAF projects loose models into the inspection mirror without copying their bodies.
    constexpr View prefix = "image/fg/";
    if (name.substr(0, prefix.size()) != prefix) return false;
    auto source = resources.open_file_source(name);
    if (!source || source->pack_member || source->member_bytes != 0) return false;
    const View path = source->selected_path;
    if (path.size() <= name.size() || !ends(path, name)) return false;
    const auto slash = path.size() - name.size() - 1;
    if (path[slash] != '/') return false;
    const auto mirror = std::filesystem::u8path(path.begin(), path.begin() + slash);
    return mirror.is_absolute() && mirror.parent_path().filename() == "game-inspect";
}
void record_name(GameInspection& result, const Resources& resources, View name, bool probe_emote) {
    if (probe_emote && !result.has_emote && inspection_psb(resources, name)) result.has_emote = true;
    constexpr View prefix = "system/table/list_";
    if (name.substr(0,prefix.size()) != prefix || !ends(name,".tbl")) return;
    const auto stem = name.substr(prefix.size(),name.size()-prefix.size()-4);
    const auto split = stem.find('_');
    const auto platform = stem.substr(0,split);
    const std::array<View,7> supported{"android","windows","ios","ps4","switch","vita","wasm"};
    if (std::find(supported.begin(),supported.end(),platform)==supported.end()) return;
    if (split != View::npos) {
        const auto lang = stem.substr(split+1);
        if (lang.empty() || !std::all_of(lang.begin(),lang.end(),[](char c) {return identifier(c) || c=='-';})) return;
        result.languages.emplace(lang);
    }
    auto& tables = platform=="android" ? result.android : platform=="windows" ? result.windows : result.other_platforms;
    tables.emplace(name.substr(sizeof("system/table/")-1));
}
std::string quote(View value) {
    std::string out(1,'"');
    constexpr char digits[]="0123456789abcdef";
    for (unsigned char c : value) {
        if (c=='"' || c=='\\') { out.push_back('\\'); out.push_back(static_cast<char>(c)); }
        else if (c<32) { out+="\\u00"; out.push_back(digits[c>>4]); out.push_back(digits[c&15]); }
        else out.push_back(static_cast<char>(c));
    }
    out.push_back('"');
    return out;
}
std::string array(const std::set<std::string>& values) {
    std::string out="[";
    for (const auto& value:values) { if (out.size()>1) out+=','; out+=quote(value); }
    return out+"]";
}
}

GameInspection inspect_android_game(const Resources& resources, std::string_view boot, std::size_t pack_count,
                                    bool probe_emote) {
    GameInspection out;
    out.pack_count=pack_count;
    resources.any_indexed_file([&](View name) { record_name(out,resources,name,probe_emote); return false; });
    if (!resources.contains(boot)) {
        out.status="blocked_missing_entry"; out.reason_code="MISSING_ENTRY";
        out.detail="Configured BOOT entry is missing: "+std::string(boot);
        return out;
    }
    out.entry=std::string(boot);
    out.framework="custom"; out.can_launch=true; out.reason_code.clear();
    out.status="ready_custom_script"; out.detail="Static inspection found no known launch obstacle.";
    auto entry=small_script(resources,boot);
    if (!entry) return out;
    const auto entry_tokens=tokens(*entry);
    if (find(entry_tokens,{":","include","(","'system/init.lua'",")"}) == entry_tokens.size()) {
        if (boot=="system/first.iet" && resources.contains("system/system/init.lua") &&
            resources.contains("system/system/init_android.lua") && resources.contains("system/csv.lua")) {
            out.framework="legacy_dual_init"; out.script_os_mode="dynamic"; out.status="ready_legacy_android";
            out.detail="Legacy Android initialization and common data are present.";
        }
        return out;
    }
    auto init=small_script(resources,"system/init.lua");
    if (!init) return out;
    const auto t=tokens(*init);
    if (!platform_table(t)) return out;
    const auto mode=script_mode(t,resources);
    if (mode.empty()) return out;
    out.framework="imel_table"; out.script_os_mode=std::string(mode);
    const bool windows=mode=="forced_windows";
    const std::string prefix=windows ? "system/table/list_windows" : "system/table/list_android";
    const auto main=prefix+".tbl";
    if (!resources.contains(main)) out.missing_required.insert(main);
    for (const auto& lang:out.languages) {
        const auto path=prefix+"_"+lang+".tbl";
        if (!resources.contains(path)) out.missing_languages.insert(path);
    }
    if (!out.missing_required.empty()) {
        out.can_launch=false;
        out.status=windows ? "blocked_missing_windows_tables" : "blocked_missing_android_tables";
        out.reason_code=windows ? "MISSING_WINDOWS_TABLES" : "MISSING_ANDROID_TABLES";
        out.detail="The platform table requested by the startup script is missing.";
    } else {
        out.status=windows ? "ready_script_windows" : "ready_android_tables";
        out.detail="The platform table requested by the startup script is present.";
    }
    return out;
}

GameInspection inspect_android_launch(const Resources& resources, std::string_view boot,
                                      std::size_t pack_count, const SystemIniConfiguration& configuration,
                                      bool probe_emote) {
    auto report = inspect_android_game(resources, boot, pack_count, probe_emote);
    // Keep the more specific missing BOOT or platform table diagnosis.
    if (report.can_launch) {
        const auto issue = detail::startup_issue(configuration, true);
        if (issue.field) {
            report.can_launch = false;
            report.status = "blocked_startup_configuration";
            report.reason_code = issue.missing_consumer ? "UNSUPPORTED_STARTUP_OPTION" : "INVALID_STARTUP_OPTION";
            report.detail = std::string("system.ini ") + issue.field +
                (issue.missing_consumer ? " is not supported by this host." : " has an invalid value.");
        }
    }
    return report;
}

std::string GameInspection::json() const {
    auto missing=missing_required;
    missing.insert(missing_languages.begin(),missing_languages.end());
    return "{\"schema_version\":1,\"can_launch\":"+std::string(can_launch?"true":"false")+
        ",\"status\":"+quote(status)+",\"framework\":"+quote(framework)+",\"script_os_mode\":"+quote(script_os_mode)+
        ",\"entry\":"+(entry?quote(*entry):"null")+",\"pack_count\":"+std::to_string(pack_count)+
        ",\"has_emote\":"+(has_emote?"true":"false")+",\"languages\":"+array(languages)+
        ",\"tables\":{\"windows\":"+array(windows)+",\"android\":"+array(android)+",\"other_platforms\":"+array(other_platforms)+
        ",\"missing\":"+array(missing)+",\"missing_required\":"+array(missing_required)+",\"missing_languages\":"+array(missing_languages)+"}"+
        ",\"reason_code\":"+(reason_code.empty()?"null":quote(reason_code))+",\"detail\":"+quote(detail)+"}";
}
}

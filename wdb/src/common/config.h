// WDB configuration: WDB_* environment variables, optionally overlaid by a
// WDB_CONFIG key=value file (environment wins over the file). The file may hold per-process sections
// ("[process <names>]" ... "[all]"; README.md "Config file sections"): environment > matching process block > global block > default.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace wdb {

struct Knob {
    const char* name;
    const char* def;   // default value as text
    const char* help;  // one line
};

// All recognised WDB_* names.
const std::vector<Knob>& known_knobs();

enum class Source { Default, File, Env, Process };  // Process: a matching "[process ...]" block of the file

// Who this process is, for the file's "[process <names>]" blocks: matched exactly as WDB_PROCESS is (evaluate_filter in
// common/process_filter.h: case-insensitive basename of the executable or of any argv token).
struct ProcessIdentity {
    std::string exe;
    std::vector<std::string> argv;
};
// This process: /proc/self/exe and /proc/self/cmdline (empty off Linux or on error). Every re-read of the WDB_CONFIG
// file passes it to Config::build, or a game's own block would be lost on reload.
ProcessIdentity self_identity();

struct FrameRange {
    uint64_t first = 0;
    uint64_t last = 0;
};

class Config {
public:
    // `env` holds "KEY=VALUE" entries (as in environ); `file_text` is the content of
    // the WDB_CONFIG file ("" if none); `who` decides which "[process ...]" blocks apply (none for an empty identity).
    // Pure: touches neither the process environment nor the disk.
    static Config build(const std::vector<std::string>& env, const std::string& file_text, const ProcessIdentity& who = {});
    // Reads environ, then the file named by WDB_CONFIG through read_config_file (an unreadable or refused file yields a
    // warning and the environment alone applies).
    static Config from_process();

    bool is_set(const std::string& name) const;     // set by env or file
    Source source(const std::string& name) const;
    std::string get_string(const std::string& name) const;  // value, else the table default, else ""
    bool get_bool(const std::string& name, bool fallback = false) const;
    std::optional<int64_t> get_int(const std::string& name) const;
    std::vector<std::string> get_list(const std::string& name) const;  // comma separated, trimmed, no empties
    // "a-b" (inclusive) or a single "a". nullopt if unset/empty/malformed (or a > b).
    std::optional<FrameRange> get_range(const std::string& name) const;

    // Problems found while building (unknown WDB_* names, unreadable or refused file); not yet logged.
    const std::vector<std::string>& warnings() const { return warnings_; }
    // Facts worth an INFO line (a WDB_CONFIG file accepted with an owner this user namespace cannot name); not yet logged.
    const std::vector<std::string>& notes() const { return notes_; }
    // The "[process ...]" headers that matched this process, in file order: "<names as written> (matched '<token>')".
    const std::vector<std::string>& matched_blocks() const { return matched_; }
    // "NAME=value (env|file|process|default)" for every known knob, in table order.
    std::vector<std::string> effective_lines() const;

    // Emit warnings and the effective config through wdb::log.
    void log_summary() const;

private:
    std::vector<std::pair<std::string, std::string>> file_;
    std::vector<std::pair<std::string, std::string>> env_;
    std::vector<std::pair<std::string, std::string>> proc_;  // from matching process blocks
    std::vector<std::string> matched_;
    std::vector<std::string> warnings_;
    std::vector<std::string> notes_;
    const std::string* find(const std::string& name, Source* src) const;
};

// ---- WDB_CONFIG file trust ----------------------------------------------------------------------------------------
// The file steers every game started with it, and the meat3 daemon points games at /tmp/meat3/wdb.conf: a local user who
// creates that path first could feed settings to another user's games. So the layer reads the file only when it is a
// regular file (not a symbolic link), owned by root or by the process's user, not writable by group or others, at most
// kConfigFileMax bytes; and, when it is not under the user's home directory, its parent directory is likewise owned by
// root or that user and not writable by group or others. Otherwise one WARN names the reason and the environment alone
// applies.
//
// User namespaces: inside an unprivileged one (bubblewrap without setuid, as Steam's pressure-vessel runs it), every
// owner the namespace does not map, root included, reads as the overflow uid (65534). There root and another user cannot
// be told apart, and refusing would refuse the daemon's root-owned file in every such game. An owner equal to the
// overflow uid is therefore accepted when the namespace does not map root (`unmapped_owner_ok`), and the acceptance
// is logged at INFO. But there another user's file looks the same as root's, and such namespaces share the host's /tmp:
// a file planted at /tmp/meat3/wdb.conf while meat3d is not running would be accepted. So a file accepted only that way
// may set only the knobs meat3 itself writes (unmapped_file_may_set: never a path such as WDB_LOG or WDB_LOG_DIR, the
// log's size, or a test switch meat3 does not use); every other line is dropped and named in one WARN. Outside such a
// namespace the rule is exact and the whole file applies.
inline constexpr size_t kConfigFileMax = 64 * 1024;

struct ConfigFileFacts {
    uint32_t file_mode = 0, file_uid = 0;  // st_mode / st_uid of the opened file (fstat on its descriptor)
    uint32_t dir_mode = 0, dir_uid = 0;    // of the directory it was opened from
    uint32_t uid = 0;                      // the process's effective uid
    bool under_home = false;               // that directory is the user's home directory or below it
    bool unmapped_owner_ok = false;        // the process's user namespace does not map root (see above)
    uint32_t unmapped_uid = 65534;         // the overflow uid (/proc/sys/kernel/overflowuid)
};
enum class ConfigRefusal { None, NotRegular, FileOwner, FileMode, DirOwner, DirMode };
struct ConfigTrust {
    ConfigRefusal refusal = ConfigRefusal::None;  // None = accepted
    bool via_unmapped = false;                    // accepted only because an owner was the overflow uid (see above)
};
// The decision, pure (tests/unit/test_config.cpp).
ConfigTrust config_file_trust(const ConfigFileFacts& f);

// What the decision needs to know about the process.
struct ConfigProcess {
    std::string home;               // the home directory ($HOME; "" = none, so nothing is under it)
    uint32_t uid = 0;               // effective uid
    bool unmapped_owner_ok = false;
    uint32_t unmapped_uid = 65534;
};
ConfigProcess config_process();  // $HOME, geteuid(), /proc/self/uid_map, /proc/sys/kernel/overflowuid

// The knobs a file accepted only via an unmapped owner may set: those meat3/core/baconator.py writes (OWN_KNOBS that
// belong in the file, and EXTRA_KNOBS; tests/test_baconator.py keeps the two lists equal).
bool unmapped_file_may_set(const std::string& name);
// `text` without the lines whose key unmapped_file_may_set refuses (and without lines that are not key=value); the
// keys dropped, each once, in *ignored. Keys are found exactly as Config::build finds them. Section header lines ("[...]")
// are kept as they are: the allowlist applies inside every block.
std::string keep_unmapped_knobs(const std::string& text, std::vector<std::string>* ignored);

// Opens `path` once (the directory, then the file relative to it with O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK), decides on
// fstat of both descriptors, reads at most kConfigFileMax bytes. false with *why set when the file cannot be opened
// ("cannot read ...") or is refused ("refused: ..."). *via_unmapped as in ConfigTrust; when it is true *text has been
// through keep_unmapped_knobs and *ignored (if given) names the keys dropped.
bool read_config_file(const std::string& path, const ConfigProcess& p, std::string* text, std::string* why,
                      bool* via_unmapped = nullptr, std::vector<std::string>* ignored = nullptr);

// A file line, after comment stripping and trimming, that is a section header: starts with '['.
inline bool is_section_line(const std::string& trimmed) { return !trimmed.empty() && trimmed[0] == '['; }

// Parsing helpers (exposed for tests).
std::string trim(const std::string& s);
std::optional<bool> parse_bool(const std::string& s);
std::vector<std::string> split_list(const std::string& s);

}  // namespace wdb

// Chaos exec, H2 (docs/CHAOS_EXEC.md 3.2): the Vulkan ICD manifests the loader would read, for a WDB_GPU_B that no ICD loaded in the
// process enumerates. Pure parts (paths, the manifest's library, which manifests to skip) are unit-tested; reading files is not.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace wdb::mirror {

// The manifest files in the loader's order: VK_DRIVER_FILES (files or directories, ':' separated), else VK_ICD_FILENAMES, else
// VK_ADD_DRIVER_FILES first and then $XDG_CONFIG_HOME (default $HOME/.config)/vulkan/icd.d, each of $XDG_CONFIG_DIRS (default
// /etc/xdg)/vulkan/icd.d, /etc/vulkan/icd.d, $XDG_DATA_HOME (default $HOME/.local/share)/vulkan/icd.d, each of $XDG_DATA_DIRS
// (default /usr/local/share:/usr/share)/vulkan/icd.d. A directory contributes its *.json files in name order (`list_dir`).
std::vector<std::string> icd_manifest_paths(const std::function<const char*(const char*)>& getenv_fn,
                                            const std::function<std::vector<std::string>(const std::string&)>& list_dir);
// "library_path" of an ICD manifest (JSON text), resolved against the manifest's directory when it contains '/' and is relative,
// else returned bare (dlopen searches). "" when absent or not an ICD manifest (no "ICD" object). A minimal scanner, no JSON library.
std::string parse_icd_library_path(const std::string& json, const std::string& manifest_dir);
// Why a manifest's library is not opened for a B of PCI vendor `bdf_vendor` (0 = unknown: only CPU ICDs are skipped); "" = open it.
// CPU ICDs (lvp, swiftshader) always; a library whose name implies another vendor (nvidia / nouveau / nvk: 0x10de, radeon / amdvlk /
// amdgpu: 0x1002, intel: 0x8086).
std::string manifest_skip_reason(const std::string& library, uint32_t bdf_vendor);
// /sys/bus/pci/devices/<bdf>/vendor as a number; 0 when unreadable.
uint32_t read_pci_vendor(const std::string& bdf);
// The default list_dir: the *.json entries of a directory, sorted; empty when it cannot be read.
std::vector<std::string> list_json_dir(const std::string& dir);
std::string read_text_file(const std::string& path, size_t max_bytes = 1 << 20);

}  // namespace wdb::mirror

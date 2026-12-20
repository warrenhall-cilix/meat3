# System tab (hardware information)

HWiNFO-style information about the machine: a tree on the left, the details of the selected entry on the right.
Everything is read-only. Nothing is read until you open the tab, and then only the section you look at.

![System tab, PCI tree](screenshots/system-pci-dark.png)

![System tab, NVMe health](screenshots/system-storage-dark.png)

(Screenshots show the made-up test machine.)

| Section | What is in it |
|---|---|
| Summary | Machine, board, BIOS version and date, CPU, memory, GPUs, disks, OS, kernel, boot mode, Secure Boot |
| CPU | Model, family/model/stepping, microcode revision, cores, threads, SMT, L3 domains (CCX/CCD), caches, virtualisation, IOMMU, governor/EPP/boost, C-states, per-core maximum and preferred-core ranking, a topology drawing, feature flags, vulnerability mitigations |
| Memory | Totals, huge pages, every slot's module from the SMBIOS table (size, type, maker, part number, rated and running speed, voltage, rank, width), ECC and EDAC counters, channels in use, NUMA, swap and zram, DIMM temperatures from the kernel's `spd5118` driver |
| Motherboard and BIOS | Board, chipset, BIOS, SMBIOS version, UEFI or legacy, Secure Boot, TPM, slots as the firmware lists them, Above-4G decoding and Resizable BAR per GPU |
| PCI tree | Root complex → root ports → bridges → devices as the kernel enumerated them, with names from `pci.ids`, class, driver, link now and maximum, IOMMU group, power state, NUMA node, BARs, MSI, SR-IOV, AER counters, ASPM, capability list |
| Storage | Each NVMe and SATA disk: model, firmware, capacity, PCIe link, temperatures and limits, health, percentage used, available spare, data read/written, power-on hours, power cycles, unsafe shutdowns, media errors, critical warnings, firmware slots, queue settings (scheduler, depth, TRIM, write cache), partitions with file system, mount options and free space, and the layout on top (LUKS, LVM, RAID, btrfs) |
| GPUs | Name, board maker, driver and version, VBIOS, VRAM size and maker, slot link, power limits, clock tables, replay counter, throttle reasons (NVIDIA, with `nvidia-smi`), firmware list (AMD, root), displays attached, installed Vulkan drivers |
| Displays | EDID: name, size, native timing, all detailed timings, refresh range, adaptive-sync hints, HDR, colour spaces, bit depth |
| USB | The USB tree with names from `usb.ids` |
| Network | Adapters: driver, firmware, link speed, offloads, errors, Wi-Fi band and signal (with `iw`) |
| Audio, Input, Bluetooth, cameras | ALSA cards and codecs, input devices, Bluetooth adapters, video devices, radio switches |
| System and firmware | Kernel and command line, clock source, EFI boot entries, loaded modules, interrupts by device, every hwmon chip with all its channels, thermal zones, power supplies, RTC and watchdogs, ACPI tables, firmware devices from `fwupd` |

## Buttons

- **Refresh** reads the selected section again. The daemon keeps a short-lived copy (static facts are read once) and
  ignores refreshes less than two seconds apart.
- **Copy** puts the selected entry and what is under it on the clipboard as text. A row has *Copy row* and
  *Copy value* in its right-click menu; Ctrl+C copies the selected rows.
- **Save report…** writes every section to a `.txt` or `.html` file.
- The **search box** looks through the whole tree. The first search reads every section once, in the background.
- **Show serial numbers, UUIDs, MAC addresses and other identifiers** is off by default. It covers the screen, Copy
  and the saved report.

## What is hidden by default

Serial numbers (board, system, chassis, memory modules, disks, displays, USB devices, batteries, GPUs), UUIDs
(system, file systems, partitions, LUKS and device-mapper, btrfs, GPU), MAC addresses, WWNs and NQNs, Wi-Fi names
and access-point addresses, disk labels, device-mapper and LUKS names, the host name, paths under `/home` and
`/run/media`, kernel command-line parameters that name a device by UUID or label (and `cryptdevice`, `root`, `resume`,
host-name parameters), and EFI boot entry names. A value that is not available is never hidden: it says why.

## Where the data comes from, and what needs root

The daemon reads everything (request `hwinfo_get`, see [PROTOCOL.md](../PROTOCOL.md)); the window only displays it.
If the daemon is not running or is an older version without `hwinfo_get`, the window reads the same data itself as
your user, and says so under the table: what only root can read then shows *not available: permission denied*.

Needs root: the SMBIOS memory modules (`/sys/firmware/dmi/tables/DMI`), serial numbers and UUIDs in
`/sys/class/dmi/id`, NVMe health (Get Log Page), PCI config space past 64 bytes (capabilities, ASPM state, payload
size), the amdgpu firmware list (debugfs).

Optional tools, used only if installed: `smartctl` (SATA health; `-n standby`, so a sleeping disk stays asleep, and
no self-test is ever started), `nvidia-smi` (VRAM, power limits, throttle reasons), `iw` (Wi-Fi), `fwupdmgr`
(firmware devices). No package is required.

## What meat³ does not do here

- It never writes to a device, never runs a SMART self-test, never sends the NVMe Identify command (so NVMe power
  states and the format list are not shown; the controller limits come from the kernel's queue files), and never
  talks to I²C/SMBus chips or SPD EEPROMs (they can upset boards and RGB controllers). DIMM temperatures appear only
  if the kernel's own `spd5118` driver is loaded.
- It does not start `vainfo`, `vulkaninfo` or a GL context: they initialise the graphics driver. Codecs, engines and
  the OpenGL version therefore say *not available*; the installed Vulkan drivers are read from their manifest files.
- No microcode date (the kernel reports only the revision), no VRAM type (not reported by the kernel).

## Links below their maximum

A link is judged against what both ends can do (the lower of the device's own maximum and its parent's). GPUs lower
their link when idle, so a GPU at Gen1 on the desktop is normal; check under load. RDNA cards have an internal PCIe
switch: the GPU endpoint's own link is the card's internal one and says nothing about the slot. The slot link is the
link above the card's own bridges, shown on the GPU entry as *Slot link*.

## Try it without installing

```sh
python3 -m meat3.hwinfo --list                 # section ids
python3 -m meat3.hwinfo summary pci storage    # as an ordinary user: root-only values say "not available"
sudo python3 -m meat3.hwinfo --html > report.html
python3 -m meat3.hwinfo --root tests/fixtures/hwinfo/pc1 storage    # the made-up test machine
```

`--show-ids` shows identifiers. The Qt window with the made-up machine:
`MEAT3_HWINFO_ROOT=tests/fixtures/hwinfo/pc1 python3 -m meat3.core.mockd --socket /tmp/m.sock &`, then
`python3 -m meat3.gui --socket /tmp/m.sock` and open the System tab.

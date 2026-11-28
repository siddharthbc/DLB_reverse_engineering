#!/usr/bin/env python3
"""Read-only Linux CPU/DLB inventory; Python 3.8+, standard library only.

Run: python3 dlb/check_hardware.py [--json]
Pipe: ssh course-host 'python3 - --json' < dlb/check_hardware.py

Only reads /proc/cpuinfo and selected sysfs text attributes, lists directories,
and checks file metadata/permissions. Never opens a device node, reads PCI
configuration/BARs, issues ioctls, changes drivers, or contacts the network.

Intel-authored DPDK driver definitions for DLB 2.0/2.5 PF/VF IDs:
https://github.com/DPDK/dpdk/blob/v25.11/drivers/event/dlb2/pf/base/dlb2_hw_types.h
Intel driver guide (native dlb2, vfio-pci, and UIO modes):
https://downloadmirror.intel.com/773770/DLB_Driver_User_Guide.pdf
"""

import argparse
import json
import os
import platform
import socket
import stat
from pathlib import Path


DLB_IDS = {
    0x2710: ("2.0", "PF"),
    0x2711: ("2.0", "VF"),
    0x2714: ("2.5", "PF"),
    0x2715: ("2.5", "VF"),
}
ID_REFERENCE = (
    "https://github.com/DPDK/dpdk/blob/v25.11/"
    "drivers/event/dlb2/pf/base/dlb2_hw_types.h"
)
ACCESS_USES_EFFECTIVE_IDS = os.access in getattr(os, "supports_effective_ids", set())


def read_text(path, warnings=None):
    try:
        return path.read_text(encoding="utf-8", errors="replace").strip()
    except OSError as exc:
        if warnings is not None:
            warnings.append("Cannot read {}: {}".format(path, exc.strerror))
        return None


def list_children(path, warnings=None):
    try:
        return sorted(path.iterdir())
    except OSError as exc:
        if warnings is not None:
            warnings.append("Cannot list {}: {}".format(path, exc.strerror))
        return []


def link_name(path):
    try:
        return path.resolve(strict=True).name if path.is_symlink() else None
    except (OSError, RuntimeError):
        return None


def parse_cpuinfo(text):
    """Report both common and any-CPU AMX flags; don't imply OS permission."""
    records = []
    for block in (text or "").split("\n\n"):
        fields = {}
        for line in block.splitlines():
            key, separator, value = line.partition(":")
            if separator:
                fields[key.strip().lower()] = value.strip()
        if "processor" in fields:
            records.append(fields)
    flag_sets = [set(row.get("flags", "").split()) for row in records]
    all_flags = set.intersection(*flag_sets) if flag_sets else set()
    any_flags = set.union(*flag_sets) if flag_sets else set()
    return {
        "models": sorted({row["model name"] for row in records if "model name" in row}),
        "logical_cpus_in_proc": len(records),
        "amx_flags_on_any_cpu": sorted(flag for flag in any_flags if flag.startswith("amx_")),
        "amx_flags_on_every_cpu": sorted(flag for flag in all_flags if flag.startswith("amx_")),
        "amx_execution_tested": False,
    }


def permission_check(path, mode):
    kwargs = {"effective_ids": True} if ACCESS_USES_EFFECTIVE_IDS else {}
    return os.access(str(path), mode, **kwargs)


def inspect_node(path, sysfs_root, known_bdfs):
    """stat/access only: never open a node, including when permissions allow it."""
    result = {"path": str(path), "exists": False, "pci_addresses": [],
              "read_allowed": False, "write_allowed": False,
              "read_write_allowed": False, "open_test_performed": False}
    try:
        info = path.stat()
    except OSError as exc:
        result["error"] = exc.strerror
        return result
    result.update({"exists": True, "mode": stat.filemode(info.st_mode),
                   "owner_uid": info.st_uid, "owner_gid": info.st_gid,
                   "is_character_device": stat.S_ISCHR(info.st_mode),
                   "read_allowed": permission_check(path, os.R_OK),
                   "write_allowed": permission_check(path, os.W_OK),
                   "read_write_allowed": permission_check(path, os.R_OK | os.W_OK)})
    if stat.S_ISCHR(info.st_mode) and hasattr(os, "major"):
        device_number = "{}:{}".format(os.major(info.st_rdev), os.minor(info.st_rdev))
        result["device_number"] = device_number
        try:
            ancestry = (sysfs_root / "dev" / "char" / device_number).resolve(strict=True)
            result["pci_addresses"] = sorted(set(ancestry.parts) & known_bdfs)
        except (OSError, RuntimeError):
            pass
    return result


def inventory(sysfs_root=Path("/sys"), proc_root=Path("/proc"), dev_root=Path("/dev")):
    warnings = []
    report = {
        "schema_version": 1,
        "hostname": socket.gethostname(),
        "os": platform.system(),
        "kernel": platform.release(),
        "effective_uid": os.geteuid() if hasattr(os, "geteuid") else None,
        "permission_identity": "effective IDs" if ACCESS_USES_EFFECTIVE_IDS else "real IDs",
        "roots": {"sysfs": str(sysfs_root), "proc": str(proc_root), "dev": str(dev_root)},
        "cpu": parse_cpuinfo(read_text(proc_root / "cpuinfo", warnings)),
        "dlb_devices": [],
        "device_nodes": [],
        "warnings": warnings,
        "pci_id_reference": ID_REFERENCE,
        "notes": [
            "Presence and permission checks do not prove usability. Device nodes are never opened; "
            "driver APIs, domain resources, ownership, IOMMU-group viability, container/LSM policy, "
            "and runtime library compatibility are not tested.",
            "AMX flags do not prove this process has tile-state permission or can execute AMX.",
            "No matching PCI function means no recognized DLB is visible in this sysfs view; "
            "hardware may be hidden, disabled, unassigned to this VM/container, or a different generation.",
            "DLB node names are not assumed to identify PCI functions. Only sysfs-linked "
            "nodes are associated; VFIO control nodes are shared infrastructure.",
        ],
    }
    if report["os"] != "Linux":
        warnings.append("Linux is required for a live inventory; supplied fixture roots can still be inspected.")

    # Path -> {role, associated BDFs}; absent expected VFIO/UIO nodes are reported too.
    candidates = {}

    def add_node(path, role, bdf=None):
        entry = candidates.setdefault(path, {"roles": set(), "bdfs": set()})
        entry["roles"].add(role)
        if bdf:
            entry["bdfs"].add(bdf)

    pci_root = sysfs_root / "bus" / "pci" / "devices"
    for pci_path in list_children(pci_root, warnings):
        vendor_text = read_text(pci_path / "vendor", warnings)
        try:
            if int(vendor_text or "", 16) != 0x8086:
                continue
            device_id = int(read_text(pci_path / "device", warnings) or "", 16)
        except ValueError:
            continue
        if device_id not in DLB_IDS:
            continue
        generation, function = DLB_IDS[device_id]
        bdf = pci_path.name
        driver = link_name(pci_path / "driver")
        group = link_name(pci_path / "iommu_group")
        report["dlb_devices"].append({
            "pci_address": bdf, "vendor_id": "8086", "device_id": "{:04x}".format(device_id),
            "generation": generation, "function": function, "driver": driver,
            "numa_node": read_text(pci_path / "numa_node"),
            "iommu_group": group,
            "physical_function": link_name(pci_path / "physfn"),
            "sriov_numvfs": read_text(pci_path / "sriov_numvfs"),
            "sriov_totalvfs": read_text(pci_path / "sriov_totalvfs"),
            "usability": "not tested",
        })
        if driver and "vfio" in driver:
            add_node(dev_root / "vfio" / "vfio", "VFIO control")
            if group:
                add_node(dev_root / "vfio" / group, "VFIO group", bdf)
            for node in list_children(pci_path / "vfio-dev"):
                add_node(dev_root / "vfio" / "devices" / node.name, "VFIO device", bdf)
        for node in list_children(pci_path / "uio"):
            add_node(dev_root / node.name, "UIO", bdf)

    for path in list_children(dev_root, warnings):
        if path.name.startswith("dlb"):
            if path.is_dir():
                for node in list_children(path, warnings):
                    if not node.is_dir():
                        add_node(node, "DLB native candidate")
            else:
                add_node(path, "DLB native candidate")

    known_bdfs = {device["pci_address"] for device in report["dlb_devices"]}
    for path, entry in sorted(candidates.items()):
        node = inspect_node(path, sysfs_root, known_bdfs)
        node["roles"] = sorted(entry["roles"])
        node["pci_addresses"] = sorted(set(node["pci_addresses"]) | entry["bdfs"])
        report["device_nodes"].append(node)
    return report


def print_plain(report):
    print("Host: {} | {} {}".format(report["hostname"], report["os"], report["kernel"]))
    print("CPU: {}".format("; ".join(report["cpu"]["models"]) or "unknown"))
    print("Logical CPUs reported: {}".format(report["cpu"]["logical_cpus_in_proc"]))
    for label, key in (("any CPU", "amx_flags_on_any_cpu"), ("every CPU", "amx_flags_on_every_cpu")):
        print("AMX flags ({}): {}".format(label, ", ".join(report["cpu"][key]) or "none reported"))
    print("Visible DLB PCI functions: {}".format(len(report["dlb_devices"])))
    for device in report["dlb_devices"]:
        print("  {pci_address} 8086:{device_id} DLB {generation} {function} driver={driver} "
              "NUMA={numa_node} IOMMU-group={iommu_group}".format(**device))
    print("Device-node permission checks ({}, effective UID {}):".format(
        report["permission_identity"], report["effective_uid"]))
    if not report["device_nodes"]:
        print("  No DLB/VFIO/UIO node candidates found for this inventory.")
    for node in report["device_nodes"]:
        print("  {} [{}] exists={} read={} write={} read+write={} PCI={}".format(
            node["path"], ", ".join(node["roles"]), node["exists"],
            node["read_allowed"], node["write_allowed"], node["read_write_allowed"],
            ",".join(node["pci_addresses"]) or "unmapped/shared control"))
        if node.get("exists") and not node.get("is_character_device"):
            print("    Not a character device; this is not proof of a usable device interface.")
        if node.get("error"):
            print("    {}".format(node["error"]))
    for warning in report["warnings"]:
        print("Warning: " + warning)
    for note in report["notes"]:
        print("Note: " + note)
    print("PCI ID source: " + report["pci_id_reference"])


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--json", action="store_true", help="emit structured JSON instead of plain text")
    parser.add_argument("--sysfs-root", type=Path, default=Path("/sys"), help="sysfs root (override for fixtures)")
    parser.add_argument("--proc-root", type=Path, default=Path("/proc"), help="proc root (override for fixtures)")
    parser.add_argument("--dev-root", type=Path, default=Path("/dev"), help="device root (override for fixtures)")
    args = parser.parse_args()
    report = inventory(args.sysfs_root, args.proc_root, args.dev_root)
    if args.json:
        print(json.dumps(report, indent=2))
    else:
        print_plain(report)


if __name__ == "__main__":
    main()

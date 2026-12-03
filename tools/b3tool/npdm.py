"""main.npdm parsing: process settings, allowed services and allowed system calls.

This tells the Phase 4 runtime exactly which kernel calls and services it
must provide (or stub).
"""
from __future__ import annotations

import struct
from typing import Dict, List

SVC_NAMES = {
    0x01: "SetHeapSize", 0x02: "SetMemoryPermission", 0x03: "SetMemoryAttribute",
    0x04: "MapMemory", 0x05: "UnmapMemory", 0x06: "QueryMemory", 0x07: "ExitProcess",
    0x08: "CreateThread", 0x09: "StartThread", 0x0A: "ExitThread", 0x0B: "SleepThread",
    0x0C: "GetThreadPriority", 0x0D: "SetThreadPriority", 0x0E: "GetThreadCoreMask",
    0x0F: "SetThreadCoreMask", 0x10: "GetCurrentProcessorNumber", 0x11: "SignalEvent",
    0x12: "ClearEvent", 0x13: "MapSharedMemory", 0x14: "UnmapSharedMemory",
    0x15: "CreateTransferMemory", 0x16: "CloseHandle", 0x17: "ResetSignal",
    0x18: "WaitSynchronization", 0x19: "CancelSynchronization", 0x1A: "ArbitrateLock",
    0x1B: "ArbitrateUnlock", 0x1C: "WaitProcessWideKeyAtomic", 0x1D: "SignalProcessWideKey",
    0x1E: "GetSystemTick", 0x1F: "ConnectToNamedPort", 0x20: "SendSyncRequestLight",
    0x21: "SendSyncRequest", 0x22: "SendSyncRequestWithUserBuffer",
    0x23: "SendAsyncRequestWithUserBuffer", 0x24: "GetProcessId", 0x25: "GetThreadId",
    0x26: "Break", 0x27: "OutputDebugString", 0x28: "ReturnFromException", 0x29: "GetInfo",
    0x2A: "FlushEntireDataCache", 0x2B: "FlushDataCache", 0x2C: "MapPhysicalMemory",
    0x2D: "UnmapPhysicalMemory", 0x2E: "GetDebugFutureThreadInfo", 0x2F: "GetLastThreadInfo",
    0x30: "GetResourceLimitLimitValue", 0x31: "GetResourceLimitCurrentValue",
    0x32: "SetThreadActivity", 0x33: "GetThreadContext3", 0x34: "WaitForAddress",
    0x35: "SignalToAddress", 0x36: "SynchronizePreemptionState",
    0x37: "GetResourceLimitPeakValue", 0x3C: "KernelDebug", 0x3D: "ChangeKernelTraceState",
    0x40: "CreateSession", 0x41: "AcceptSession", 0x42: "ReplyAndReceiveLight",
    0x43: "ReplyAndReceive", 0x44: "ReplyAndReceiveWithUserBuffer", 0x45: "CreateEvent",
    0x48: "MapPhysicalMemoryUnsafe", 0x49: "UnmapPhysicalMemoryUnsafe",
    0x4A: "SetUnsafeLimit", 0x4B: "CreateCodeMemory", 0x4C: "ControlCodeMemory",
    0x4D: "SleepSystem", 0x4E: "ReadWriteRegister", 0x4F: "SetProcessActivity",
    0x50: "CreateSharedMemory", 0x51: "MapTransferMemory", 0x52: "UnmapTransferMemory",
    0x53: "CreateInterruptEvent", 0x54: "QueryPhysicalAddress", 0x55: "QueryIoMapping",
    0x56: "CreateDeviceAddressSpace", 0x57: "AttachDeviceAddressSpace",
    0x58: "DetachDeviceAddressSpace", 0x59: "MapDeviceAddressSpaceByForce",
    0x5A: "MapDeviceAddressSpaceAligned", 0x5C: "UnmapDeviceAddressSpace",
    0x5D: "InvalidateProcessDataCache", 0x5E: "StoreProcessDataCache",
    0x5F: "FlushProcessDataCache", 0x60: "DebugActiveProcess", 0x61: "BreakDebugProcess",
    0x62: "TerminateDebugProcess", 0x63: "GetDebugEvent", 0x64: "ContinueDebugEvent",
    0x65: "GetProcessList", 0x66: "GetThreadList", 0x67: "GetDebugThreadContext",
    0x68: "SetDebugThreadContext", 0x69: "QueryDebugProcessMemory",
    0x6A: "ReadDebugProcessMemory", 0x6B: "WriteDebugProcessMemory",
    0x6C: "SetHardwareBreakPoint", 0x6D: "GetDebugThreadParam", 0x6F: "GetSystemInfo",
    0x70: "CreatePort", 0x71: "ManageNamedPort", 0x72: "ConnectToPort",
    0x73: "SetProcessMemoryPermission", 0x74: "MapProcessMemory", 0x75: "UnmapProcessMemory",
    0x76: "QueryProcessMemory", 0x77: "MapProcessCodeMemory", 0x78: "UnmapProcessCodeMemory",
    0x79: "CreateProcess", 0x7A: "StartProcess", 0x7B: "TerminateProcess",
    0x7C: "GetProcessInfo", 0x7D: "CreateResourceLimit", 0x7E: "SetResourceLimitLimitValue",
    0x7F: "CallSecureMonitor",
}

ADDRESS_SPACES = {0: "32-bit", 1: "64-bit (36-bit, old)", 2: "32-bit (no reserved region)", 3: "64-bit (39-bit)"}


def _cstr(b: bytes) -> str:
    return b.split(b"\0", 1)[0].decode("utf-8", "replace")


def _trailing_ones(v: int) -> int:
    n = 0
    while v & 1:
        n += 1
        v >>= 1
    return n


def parse_npdm(data: bytes) -> dict:
    if data[:4] != b"META":
        raise ValueError("not an NPDM file")
    flags = data[0x0C]
    out: dict = {
        "name": _cstr(data[0x20:0x30]),
        "product_code": _cstr(data[0x30:0x40]),
        "is_64bit": bool(flags & 1),
        "address_space": ADDRESS_SPACES.get((flags >> 1) & 7, str((flags >> 1) & 7)),
        "main_thread_priority": data[0x0E],
        "main_thread_core": data[0x0F],
        "system_resource_size": struct.unpack_from("<I", data, 0x14)[0],
        "version": struct.unpack_from("<I", data, 0x18)[0],
        "main_thread_stack_size": struct.unpack_from("<I", data, 0x1C)[0],
    }

    aci_off, aci_size = struct.unpack_from("<II", data, 0x70)
    aci = data[aci_off : aci_off + aci_size]
    if aci[:4] != b"ACI0":
        raise ValueError("NPDM has no ACI0 section")
    out["program_id"] = f"{struct.unpack_from('<Q', aci, 0x10)[0]:016X}"
    sac_off, sac_size, kac_off, kac_size = struct.unpack_from("<IIII", aci, 0x28)
    out["services"] = _parse_sac(aci[sac_off : sac_off + sac_size])
    out.update(_parse_kac(aci[kac_off : kac_off + kac_size]))
    return out


def _parse_sac(sac: bytes) -> Dict[str, List[str]]:
    access, host = [], []
    i = 0
    while i < len(sac):
        ctrl = sac[i]
        n = (ctrl & 7) + 1
        name = sac[i + 1 : i + 1 + n].decode("ascii", "replace")
        (host if ctrl & 0x80 else access).append(name)
        i += 1 + n
    return {"access": sorted(access), "host": sorted(host)}


def _parse_kac(kac: bytes) -> dict:
    svcs = set()
    out: dict = {}
    for (v,) in struct.iter_unpack("<I", kac[: len(kac) & ~3]):
        kind = _trailing_ones(v)
        if kind == 3:  # core / priority range
            out["thread_info"] = {
                "lowest_priority": (v >> 4) & 0x3F,
                "highest_priority": (v >> 10) & 0x3F,
                "min_core": (v >> 16) & 0xFF,
                "max_core": (v >> 24) & 0xFF,
            }
        elif kind == 4:  # allowed system calls, 24 per descriptor
            mask, index = (v >> 5) & 0xFFFFFF, (v >> 29) & 7
            for bit in range(24):
                if mask & (1 << bit):
                    svcs.add(index * 24 + bit)
        elif kind == 13:
            out["program_type"] = (v >> 14) & 7
        elif kind == 14:
            out["kernel_version"] = f"{(v >> 19) & 0x1FFF}.{(v >> 15) & 0xF}"
        elif kind == 15:
            out["handle_table_size"] = (v >> 16) & 0x3FF
    out["syscalls"] = [
        {"id": f"0x{s:02X}", "name": SVC_NAMES.get(s, f"Svc0x{s:02X}")} for s in sorted(svcs)
    ]
    return out

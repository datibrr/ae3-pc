"""Limit the compiler pool to the requested level and available Windows memory."""
import ctypes
import os

GIB = 1 << 30
PER_JOB_BYTES = 2 * GIB
RESERVE_BYTES = 1 * GIB
CAP = 4


def memory_jobs(requested, available, per_job=PER_JOB_BYTES, reserve=RESERVE_BYTES, cap=CAP):
    """Return (jobs, reason). requested = cfg.jobs (1-32); available = freie Bytes oder None."""
    if type(requested) is not int or not 1 <= requested <= 32:
        raise ValueError("requested must be an int from 1 to 32")
    if type(per_job) is not int or per_job <= 0 or type(reserve) is not int or reserve < 0:
        raise ValueError("per_job must be positive and reserve non-negative")
    if type(cap) is not int or cap < 1:
        raise ValueError("cap must be at least 1")
    if type(available) is not int or available < 0:
        return 1, "unbekannt"
    by_memory = max(0, available - reserve) // per_job
    jobs = max(1, min(requested, cap, by_memory))
    if by_memory < 1:
        return 1, "wenig-speicher"
    if jobs == by_memory and by_memory < min(requested, cap):
        return jobs, "speicher"
    if jobs == requested and requested <= cap:
        return jobs, "stufe"
    return jobs, "obergrenze"


class _MemoryStatus(ctypes.Structure):
    _fields_ = [("length", ctypes.c_ulong), ("load", ctypes.c_ulong),
                ("total_phys", ctypes.c_ulonglong), ("avail_phys", ctypes.c_ulonglong),
                ("total_page", ctypes.c_ulonglong), ("avail_page", ctypes.c_ulonglong),
                ("total_virtual", ctypes.c_ulonglong), ("avail_virtual", ctypes.c_ulonglong),
                ("avail_extended", ctypes.c_ulonglong)]


def available_memory():
    """Freie Bytes jetzt: das Kleinere aus freiem physischem Speicher und freiem Commit. Sonst None."""
    if os.name != "nt":
        return None
    try:
        kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        query = kernel32.GlobalMemoryStatusEx
        query.argtypes = [ctypes.POINTER(_MemoryStatus)]
        query.restype = ctypes.c_int
        status = _MemoryStatus()
        status.length = ctypes.sizeof(_MemoryStatus)
        if not query(ctypes.byref(status)):
            return None
    except (OSError, AttributeError):
        return None
    return min(status.avail_phys, status.avail_page)

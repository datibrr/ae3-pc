"""Serialize visible sessions and benchmarks across Windows launch contexts."""
from contextlib import contextmanager
from datetime import datetime
import errno
import json
import msvcrt
import os
from pathlib import Path
import sys

# Per project folder; AE3_GUEST_START_LOCK points several worktrees at one shared lock file.
LOCK_PATH = Path(os.environ.get('AE3_GUEST_START_LOCK')
                 or Path(__file__).resolve().parents[4] / 'local' / 'tmp' / '.native_guest_start.lock')


def _owner_path(lock_path):
    return lock_path.with_name(lock_path.name + '.owner.json')


def read_holder(lock_path=None):
    """Zuletzt eingetragener Inhaber; nur Auskunft, nie Grundlage der Entscheidung."""
    try:
        return json.loads(_owner_path(Path(lock_path or LOCK_PATH)).read_text(encoding='utf-8'))
    except (OSError, ValueError):
        return None


@contextmanager
def guest_start_lock(label, lock_path=None):
    """(True, Angaben) mit gehaltener Sperre oder (False, letzter Inhaber) ohne zu warten."""
    path = Path(lock_path or LOCK_PATH)
    path.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(path, os.O_RDWR | os.O_CREAT | os.O_BINARY, 0o666)
    acquired = False
    try:
        os.lseek(fd, 0, os.SEEK_SET)
        try:
            msvcrt.locking(fd, msvcrt.LK_NBLCK, 1)
            acquired = True
        except OSError as error:
            if error.errno not in (errno.EACCES, errno.EAGAIN, errno.EDEADLK):
                raise
            yield False, read_holder(path)
            return
        info = dict(label=label, pid=os.getpid(), since=datetime.now().isoformat(timespec='seconds'))
        owner = _owner_path(path)
        temporary = owner.with_name(owner.name + f'.{os.getpid()}.tmp')
        temporary.write_text(json.dumps(info, ensure_ascii=False) + '\n', encoding='utf-8')
        temporary.replace(owner)
        yield True, info
    finally:
        try:
            if acquired:
                os.lseek(fd, 0, os.SEEK_SET)
                msvcrt.locking(fd, msvcrt.LK_UNLCK, 1)
        finally:
            os.close(fd)


BLOCKED = 75


@contextmanager
def exclusive_guest_start(label, lock_path=None):
    """Für Skripte: Sperre halten oder mit genau einem Satz auf stderr und Exit 75 enden (kein Traceback)."""
    with guest_start_lock(label, lock_path) as (acquired, holder):
        if not acquired:
            who = f"{holder.get('label')} (PID {holder.get('pid')}, seit {holder.get('since')})" if holder else 'unbekannt'
            print(f'Gaststart blockiert: ein anderer nativer Lauf hält die gemeinsame Startsperre – {who}.',
                  file=sys.stderr, flush=True)
            raise SystemExit(BLOCKED)
        yield holder

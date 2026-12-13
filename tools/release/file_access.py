"""Bounded retries for individual Windows file operations during setup."""

import time


def retry_locked(operation, *args, attempts=10, **kwargs):
    for attempt in range(attempts):
        try:
            return operation(*args, **kwargs)
        except PermissionError as error:
            if getattr(error, "winerror", None) not in (5, 32, 33) or attempt + 1 == attempts:
                raise
            time.sleep(min(0.1 * 2 ** attempt, 3.0))


def write_atomic(path, text, *, attempts=10):
    temporary = path.with_suffix(path.suffix + ".tmp")
    retry_locked(temporary.write_text, text, encoding="utf-8", attempts=attempts)
    retry_locked(temporary.replace, path, attempts=attempts)

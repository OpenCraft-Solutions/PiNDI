"""config.txt on the boot partition: read from and written through its verified copy."""
from .config import CONFIG_TXT
from .guard_store import guard_base, guard_save, GuardError
from .util import write_atomic


def boot_config_text():
    """config.txt to edit: its verified copy if there is one (an edit must not build on a damaged file)."""
    return guard_base(CONFIG_TXT)


def write_boot_config(new):
    """Write config.txt (takes effect at the next boot) and make it the verified copy. Call with guard_lock()."""
    write_atomic(CONFIG_TXT, new, None)
    if not guard_save(CONFIG_TXT, new.encode("utf-8")):
        raise GuardError("config.txt was not stored correctly on the memory card (it did not read back as "
                         "written). Try again; if it keeps happening, replace the card.")

"""Password checks with PAM (through ctypes: no extra packages) and the admin group check."""
import ctypes
import ctypes.util
import grp
import pwd
import threading

from .config import ADMIN_GROUP


class _PamMessage(ctypes.Structure):
    _fields_ = [("msg_style", ctypes.c_int), ("msg", ctypes.c_char_p)]


class _PamResponse(ctypes.Structure):
    _fields_ = [("resp", ctypes.c_void_p), ("resp_retcode", ctypes.c_int)]


_CONV_FUNC = ctypes.CFUNCTYPE(
    ctypes.c_int, ctypes.c_int,
    ctypes.POINTER(ctypes.POINTER(_PamMessage)),
    ctypes.POINTER(ctypes.POINTER(_PamResponse)),
    ctypes.c_void_p)


class _PamConv(ctypes.Structure):
    _fields_ = [("conv", _CONV_FUNC), ("appdata_ptr", ctypes.c_void_p)]


_libpam = ctypes.CDLL(ctypes.util.find_library("pam"))


_libc = ctypes.CDLL(ctypes.util.find_library("c"))


_libc.calloc.restype = ctypes.c_void_p


_libc.calloc.argtypes = [ctypes.c_size_t, ctypes.c_size_t]


_libc.strdup.restype = ctypes.c_void_p


_libc.strdup.argtypes = [ctypes.c_char_p]


_libpam.pam_start.argtypes = [ctypes.c_char_p, ctypes.c_char_p,
                              ctypes.POINTER(_PamConv), ctypes.POINTER(ctypes.c_void_p)]


_libpam.pam_authenticate.argtypes = [ctypes.c_void_p, ctypes.c_int]


_libpam.pam_acct_mgmt.argtypes = [ctypes.c_void_p, ctypes.c_int]


_libpam.pam_end.argtypes = [ctypes.c_void_p, ctypes.c_int]


_pam_lock = threading.Lock()


PAM_PROMPT_ECHO_OFF = 1


def check_password(user, password):
    """True if user/password is a valid login (same check as SSH)."""
    secret = password.encode()

    @_CONV_FUNC
    def conv(n, msgs, resp, _data):
        addr = _libc.calloc(n, ctypes.sizeof(_PamResponse))
        if not addr:
            return 5  # PAM_BUF_ERR
        replies = ctypes.cast(addr, ctypes.POINTER(_PamResponse))
        for i in range(n):
            if msgs[i].contents.msg_style == PAM_PROMPT_ECHO_OFF:
                replies[i].resp = _libc.strdup(secret)  # freed by PAM
        resp[0] = replies
        return 0

    handle = ctypes.c_void_p()
    conversation = _PamConv(conv, None)
    with _pam_lock:
        if _libpam.pam_start(b"pindi-web", user.encode(), ctypes.byref(conversation),
                             ctypes.byref(handle)) != 0:
            return False
        rc = _libpam.pam_authenticate(handle, 0)
        if rc == 0:
            rc = _libpam.pam_acct_mgmt(handle, 0)
        _libpam.pam_end(handle, rc)
    return rc == 0


def admin_user():
    """An administrator to sign a session in as (the first member of the admin group), or "" if none."""
    try:
        group = grp.getgrnam(ADMIN_GROUP)
    except KeyError:
        return ""
    users = list(group.gr_mem) + sorted(p.pw_name for p in pwd.getpwall() if p.pw_gid == group.gr_gid)
    return next((u for u in users if is_admin(u)), "")


def is_admin(user):
    try:
        entry = pwd.getpwnam(user)
        group = grp.getgrnam(ADMIN_GROUP)
    except KeyError:
        return False
    return user in group.gr_mem or entry.pw_gid == group.gr_gid

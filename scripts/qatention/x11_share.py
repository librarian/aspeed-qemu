# SPDX-License-Identifier: GPL-2.0-or-later
"""Read-only, disposable CD share for the X11SSL-F CGI viewer test."""

from http.cookiejar import CookieJar
import os
from pathlib import Path
import pwd
import re
import socket
import ssl
import subprocess
import sys
from urllib.request import (HTTPCookieProcessor, HTTPSHandler, ProxyHandler,
                            Request, build_opener)


def isolate():
    # The 2.6.28 CIFS client requires SMB1 and pings the server first.
    # Run the entire test inside its own network namespace. The slirp
    # gateway can reach loopback there without exposing the host or LAN.
    parent = os.environ.pop("QATENTION_PARENT_NET", None)
    net = os.readlink("/proc/self/ns/net")
    if parent is None:
        os.environ["QATENTION_PARENT_NET"] = net
        os.execvp("unshare", [
            "unshare", "--map-current-user", "--net", "--keep-caps",
            "sh", "-ec", 'ip link set lo up; '
            'echo 445 > /proc/sys/net/ipv4/ip_unprivileged_port_start; exec "$@"',
            "sh", sys.executable, "-B", *sys.argv,
        ])
    if net == parent or socket.if_nameindex() != [(1, "lo")]:
        raise RuntimeError("X11 requires an isolated loopback network")


def serve(work):
    share = work / "cd"
    share.mkdir()
    os.link(work / "test.iso", share / "test.iso")
    # Keep Samba's state files outside the only exported directory.
    config = work / "smb.conf"
    config.write_text(f"""[global]
interfaces = 127.0.0.1
bind interfaces only = yes
smb ports = 445
server min protocol = NT1
map to guest = Bad User
guest account = {pwd.getpwuid(os.getuid()).pw_name}
disable netbios = yes
load printers = no
printing = bsd
printcap name = /dev/null
lock directory = {work}
private dir = {work}
pid directory = {work}
state directory = {work}
cache directory = {work}
ncalrpc dir = {work}/ncalrpc
winbindd socket directory = {work}/winbind
[cd]
path = {share}
guest ok = yes
read only = yes
""")
    return subprocess.Popen(["smbd", "--foreground", "--no-process-group",
                             "--debug-stdout", "--configfile", config],
                            cwd=work, stdin=subprocess.DEVNULL,
                            stdout=subprocess.DEVNULL, start_new_session=True)


def configure(port):
    """Provision the disposable BMC's share once, like its CD-ROM web page."""
    base = f"https://127.0.0.1:{port}/"
    web = build_opener(ProxyHandler({}), HTTPCookieProcessor(CookieJar()),
                       HTTPSHandler(context=ssl._create_unverified_context()))

    def request(path, data=None, **headers):
        req = Request(base + "cgi/" + path, data, {"Referer": base, **headers})
        with web.open(req, timeout=15) as response:
            return response.read(1024 * 1024)

    request("login.cgi", b"name=ADMIN&pwd=ADMIN")
    try:
        menu = request("url_redirect.cgi?url_name=topmenu")
        token = re.search(rb'SmcCsrfInsert\s*\("CSRF_TOKEN",\s*"([^"]+)"', menu)
        if not token or request(
                "op.cgi", b"op=config_iso&host=10.0.3.2&path=%5Ccd%5Ctest.iso&user=guest&pwd=",
                CSRF_TOKEN=token[1].decode("ascii")).strip() != b"ok":
            raise RuntimeError("X11 CD-ROM share setup failed")
    finally:
        request("logout.cgi")

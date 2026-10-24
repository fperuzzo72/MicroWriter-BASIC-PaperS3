#!/bin/sh
# Install the console mirror on the Pi. Run from this folder:
#   sudo sh install.sh [user]
# user (default: the one running sudo) gets passwordless start/stop/restart
# of the service, for fsp-terminal.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
user=${1:-${SUDO_USER:-}}

install -d /usr/local/lib/eink-term
install -m 755 "$here/eink_term.py" "$here/term_view.py" /usr/local/lib/eink-term/
install -m 644 "$here/fsp-terminal.service" /etc/systemd/system/fsp-terminal.service

if [ -n "$user" ]; then
    f=/etc/sudoers.d/022_fsp-terminal
    echo "$user ALL=(root) NOPASSWD: /usr/bin/systemctl start fsp-terminal.service, /usr/bin/systemctl stop fsp-terminal.service, /usr/bin/systemctl restart fsp-terminal.service" > "$f"
    chmod 0440 "$f"
    visudo -cf "$f"
fi

systemctl daemon-reload
systemctl enable --now fsp-terminal.service
systemctl --no-pager --lines=3 status fsp-terminal.service || true

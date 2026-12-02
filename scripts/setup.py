#!/usr/bin/env python3
"""Prefer OmaCards or standalone Hyprcards when available; otherwise use the detected card menu."""
import os
import shutil
import subprocess
import sys

from workflow import main as menu_main, omarchy_running


def open_panel(command, timeout=3, env=None):
    try:
        result = subprocess.run(command, capture_output=True, text=True, timeout=timeout, env=env)
        return result.returncode == 0 and result.stdout.strip() == 'ok'
    except (OSError, subprocess.TimeoutExpired):
        return False


def main():
    arguments = sys.argv[1:]
    if '--legacy' in arguments:
        sys.argv.remove('--legacy')
        return menu_main()
    page = 'edit' if arguments == ['--cards'] else 'library' if arguments == ['--launch'] else None
    if page and os.environ.get('HYPRFLIP_MENU', 'auto').strip().lower() in ('', 'auto'):
        available = omarchy_running()
        if available and open_panel(
            ['omarchy-shell', 'omacards', 'open', page],
            timeout=3,
            env=os.environ | {'OMARCHY_SHELL_IPC_TIMEOUT': '2s'},
        ):
            return 0
        hyprcards = shutil.which('hyprcards')
        if hyprcards and open_panel([hyprcards, 'open', page], timeout=5):
            return 0
        return menu_main(omarchy_available=available)
    return menu_main()


if __name__ == '__main__':
    raise SystemExit(main())

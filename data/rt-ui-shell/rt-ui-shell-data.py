#!/usr/bin/env python3
"""mutter-rt: the data directory that loads mutter-rt's changes to the
shell's JS (extensions/mutter-rt-ui@mutter-rt) into the UI gnome-shell.

  rt-ui-shell-data.py MODE OUT

MODE is the session mode the UI would run in ('' or 'user' when none).
Writes OUT/gnome-shell/{modes,extensions} and prints the mode to start the
UI with; the UI gets OUT first in XDG_DATA_DIRS. The extension is a mode
extension (always on in that mode, no setting of the user's changes):
- a mode from a file (e.g. ubuntu): a copy of that file under the same name,
  the extension added; the first one in the data directories wins;
- the built-in 'user' mode: 'mutter-rt-user', a mode whose parent is 'user'
  (built-in modes cannot be shadowed).
Prints MODE unchanged and writes nothing usable when the mode's file is not
found: the UI runs as it is.

SPDX-License-Identifier: GPL-2.0-or-later
"""
import json
import os
import sys

UUID = 'mutter-rt-ui@mutter-rt'
HERE = os.path.dirname(os.path.abspath(__file__))


def data_dirs():
    return [d for d in os.environ.get('XDG_DATA_DIRS', '/usr/local/share:/usr/share').split(':') if d]


def main():
    mode, out = sys.argv[1], sys.argv[2]
    modes = os.path.join(out, 'gnome-shell', 'modes')
    exts = os.path.join(out, 'gnome-shell', 'extensions')
    os.makedirs(modes, exist_ok=True)
    os.makedirs(exts, exist_ok=True)
    if mode in ('', 'user'):
        name, spec = 'mutter-rt-user', {'parentMode': 'user', 'enabledExtensions': [UUID]}
    else:
        src = next((p for p in (os.path.join(d, 'gnome-shell', 'modes', mode + '.json')
                                for d in data_dirs() if os.path.realpath(d) != os.path.realpath(out))
                    if os.path.isfile(p)), None)
        if not src:
            print(mode)
            return
        with open(src) as f:
            spec = json.load(f)
        spec['enabledExtensions'] = list(spec.get('enabledExtensions', [])) + [UUID]
        name = mode
    with open(os.path.join(modes, name + '.json'), 'w') as f:
        json.dump(spec, f, indent=4)
    link = os.path.join(exts, UUID)
    if os.path.lexists(link):
        os.remove(link)
    os.symlink(os.path.join(HERE, 'extensions', UUID), link)
    print(name)


if __name__ == '__main__':
    main()

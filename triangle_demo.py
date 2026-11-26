#!/usr/bin/env python3
"""Live terminal view of the triangle demo (firmware/demo_*), over USB serial.

  python3 triangle_demo.py                 # opens its own Terminal window (macOS)
  python3 triangle_demo.py --here          # draw in this terminal instead
  python3 triangle_demo.py --port /dev/cu.usbserial-02E4BCBF   # pick the port yourself

Plug the Speaker board into the laptop by USB. It sends a "DEMO {json}" line
20 times a second; this draws Left ---- Speaker ---- Right, the three
distances, the position t (0 = Left, 1 = Right), the filter cutoff and a volume
fader: up/down arrows (or + / -) change the volume by 5%, sent to the board
over the same cable. The board remembers it.
With several boards plugged in, it finds the one sending DEMO lines.
Close the Arduino serial monitor first: only one program can hold the port.
Ctrl-C quits.
"""
import argparse
import glob
import json
import os
import re
import select
import shutil
import subprocess
import sys
import termios
import time
import tty

SELF = os.path.abspath(__file__)


def open_port(path):
    """Open a serial port raw at 115200 baud with only the standard library (no pyserial).
    Configured on the open descriptor: macOS forgets stty settings once stty closes it."""
    fd = os.open(path, os.O_RDWR | os.O_NONBLOCK | os.O_NOCTTY)
    attrs = termios.tcgetattr(fd)
    attrs[0] = 0                                                    # iflag: raw input
    attrs[1] = 0                                                    # oflag: raw output
    attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL         # cflag: 8N1, no modem control
    attrs[3] = 0                                                    # lflag: no echo, no line editing
    attrs[4] = attrs[5] = termios.B115200                           # ispeed, ospeed
    termios.tcsetattr(fd, termios.TCSANOW, attrs)
    termios.tcflush(fd, termios.TCIFLUSH)
    return fd


def lines(fd, on_key=None):
    """Yield complete lines from fd; yields None every 0.25 s while nothing arrives.
    With on_key, keystrokes on stdin are passed to it as they come."""
    buf = b''
    watch = [fd] + ([sys.stdin.fileno()] if on_key else [])
    while True:
        ready, _, _ = select.select(watch, [], [], 0.25)
        if on_key and sys.stdin.fileno() in ready:
            on_key(os.read(sys.stdin.fileno(), 64))
            ready.remove(sys.stdin.fileno())
        if not ready:
            yield None
            continue
        chunk = os.read(fd, 4096)
        if not chunk:
            raise OSError('board unplugged')
        buf += chunk
        *done, buf = buf.split(b'\n')
        for line in done:
            yield line.decode(errors='replace').strip()


def candidates():
    return sorted(glob.glob('/dev/cu.usbserial-*') + glob.glob('/dev/cu.usbmodem*') +
                  glob.glob('/dev/cu.SLAB_USBtoUART*') + glob.glob('/dev/ttyUSB*'))


def find_speaker():
    """Return (path, fd) of the first port that sends DEMO lines within 2 s."""
    while True:
        for path in candidates():
            try:
                fd = open_port(path)
            except (OSError, termios.error):
                continue
            end = time.time() + 2
            for line in lines(fd):
                if line and line.startswith('DEMO {'):
                    return path, fd
                if time.time() > end:
                    break
            os.close(fd)
        draw(None, None, 'plug the Speaker board into this laptop by USB')
        time.sleep(1)


def parse(line):
    # printf writes unknown values as nan / inf; json wants NaN.
    return json.loads(re.sub(r'-?inf', 'NaN', re.sub(r'-?nan', 'NaN', line[5:])))


def fmt_cm(cm, ok=True):
    if cm is None or cm != cm:  # None or NaN
        return '   --   '
    return f'{cm / 30.48:5.2f} ft' + ('' if ok else ' (lost)')


def fader(volume):
    if volume is None:
        return '  Volume   (waiting for the board)'
    filled = round(volume / 100 * 30)
    return f"  Volume   {'█' * filled}{'░' * (30 - filled)}  {volume:3d}%    ↑/↓ or +/-"


def draw(d, port, error, volume=None):
    width = max(30, min(shutil.get_terminal_size().columns, 100) - 4)
    out = ['\033[H\033[2J', f'  TRIANGLE DEMO   speaker on {port or "?"}', '']
    if error:
        out += [f'  waiting: {error}']
        print('\n'.join(out), flush=True)
        return
    t = d.get('t')
    line = ['─'] * width
    if t is not None and t == t:
        line[min(width - 1, max(0, round(t * (width - 1))))] = '●'
    out += ['  L ' + ''.join(line) + ' R', '']
    out += [f"  Left  -> speaker   {fmt_cm(d['left_cm'], d['left_ok'])}",
            f"  Right -> speaker   {fmt_cm(d['right_cm'], d['right_ok'])}",
            f"  Left  <-> Right    {fmt_cm(d['baseline_cm'])}"
            + ('' if d['baseline_cm'] == d['baseline_cm'] else '   (not measured yet: using dL/(dL+dR))'),
            '']
    if d['sounding']:
        out += [f"  position t = {t:4.2f}      filter = {d['cutoff']:5.0f} Hz      {d.get('bpm', 0):3.0f} BPM"]
        if d.get('using') in ('left', 'right'):
            other = 'right' if d['using'] == 'left' else 'left'
            out += [f"  ({other} lost, probably too close: going by {d['using']} + baseline)"]
    else:
        missing = [n for n in ('left', 'right') if not d[f'{n}_ok']]
        out += [f"  silent: no reading from {' and '.join(missing) or '?'}"]
    out += ['', fader(volume if volume is not None else d.get('volume')),
            '', '  Left: filter 200 Hz, 130 BPM  ·  Right: filter 3000 Hz, 170 BPM  ·  Ctrl-C quits']
    print('\n'.join(out), flush=True)


def run(port):
    while True:
        try:
            if port:
                path, fd = port, open_port(port)
            else:
                path, fd = find_speaker()
            last = time.time()
            latest = {}     # newest status from the board
            wanted = [None]  # volume just asked for, shown until the board confirms it

            def on_key(keys):
                steps = (keys.count(b'\x1b[A') + keys.count(b'\x1b[C') + keys.count(b'+') + keys.count(b'=')
                         - keys.count(b'\x1b[B') - keys.count(b'\x1b[D') - keys.count(b'-') - keys.count(b'_'))
                current = wanted[0] if wanted[0] is not None else latest.get('volume')
                if not steps or current is None:
                    return
                wanted[0] = max(0, min(100, current + 5 * steps))
                os.write(fd, f'V{wanted[0]}\n'.encode())
                if latest:
                    draw(latest, path, None, wanted[0])

            for line in lines(fd, on_key):
                if line and line.startswith('DEMO {'):
                    try:
                        latest = parse(line)
                        if latest.get('volume') == wanted[0]:
                            wanted[0] = None
                        draw(latest, path, None, wanted[0])
                        last = time.time()
                    except ValueError:
                        pass  # a line cut short at connect time
                elif time.time() - last > 1:
                    draw(None, path, 'no data from the Speaker board (is demo_speaker flashed?)')
        except (OSError, termios.error) as e:
            draw(None, port, e)
            time.sleep(1)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--here', action='store_true', help='draw in this terminal, no new window')
    p.add_argument('--port', help='serial port of the Speaker board (default: find it)')
    a = p.parse_args()
    if not a.here and sys.platform == 'darwin':
        cmd = f"clear && '{sys.executable}' '{SELF}' --here" + (f" --port '{a.port}'" if a.port else '')
        subprocess.run(['osascript', '-e', f'tell application "Terminal" to do script "{cmd}"',
                        '-e', 'tell application "Terminal" to activate'], check=True, capture_output=True)
        print('Opened the triangle demo view in a new Terminal window.')
        return
    saved = termios.tcgetattr(sys.stdin) if sys.stdin.isatty() else None
    try:
        if saved:
            tty.setcbreak(sys.stdin)  # single keys, no Enter needed
        run(a.port)
    except KeyboardInterrupt:
        print()
    finally:
        if saved:
            termios.tcsetattr(sys.stdin, termios.TCSADRAIN, saved)


if __name__ == '__main__':
    main()

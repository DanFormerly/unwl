# unwl

Control the mouse, keyboard and windows, and take screenshots, on KDE Plasma Wayland from the command line. One small C file.

## Contents

- [Requirements](#requirements)
- [Install](#install)
- [Quick start](#quick-start)
- [Commands](#commands)
- [Behaviour in detail](#behaviour-in-detail)
- [Exit codes and errors](#exit-codes-and-errors)
- [Scripting tips](#scripting-tips)
- [Using unwl from Python](#using-unwl-from-python)
- [How it works](#how-it-works)
- [Troubleshooting](#troubleshooting)
- [Security](#security)
- [Limitations](#limitations)
- [Uninstall](#uninstall)

## Requirements

- KDE Plasma 6 on Wayland. unwl uses KWin scripting, so other compositors are not supported.
- To build: gcc, pkg-config, and the development files for libsystemd, libevdev and libpng.
- To inject input: write access to `/dev/uinput`.
- For `watch`: read access to `/dev/input/event*` (usually the `input` group).
- For starting on login: a systemd user session.

## Install

    sh install.sh

The script:

1. checks for gcc, pkg-config, libsystemd, libevdev and libpng,
2. builds `unwl` in a temporary directory,
3. installs it to `~/.local/bin/unwl`, and writes `~/.local/share/applications/unwl.desktop` so KWin allows screenshots,
4. asks whether to start the daemon on login (the default is **no**),
5. warns if `/dev/uinput` is not writable or `~/.local/bin` is not in your `PATH`.

It does not use `sudo`, and it refuses to run as root.

| Option | Effect |
|---|---|
| (none, in a terminal) | Asks about startup |
| (none, no terminal) | Leaves the startup setting alone; restarts the service if it is running |
| `--startup` | Turns startup on without asking |
| `--no-startup` | Turns startup off without asking |
| `-h`, `--help` | Shows help |

### Startup on login

Answering **yes** writes `~/.config/systemd/user/unwl.service` (replacing any file already there), stops a daemon you started by hand, then enables and starts the service.

Answering **no** disables and stops the service if that file exists. Pressing Enter counts as no.

Manage the service with:

    systemctl --user status unwl
    systemctl --user restart unwl
    systemctl --user stop unwl              # until next login
    systemctl --user disable --now unwl     # for good
    journalctl --user -u unwl               # daemon messages

Read [Security](#security) before turning it on.

### Updating

Run `sh install.sh` again. If you answer the startup question with yes, the new build is started for you. Otherwise restart any running daemon yourself.

### Arch and CachyOS package

Instead of `install.sh`, you can build and install a pacman package. This needs the `base-devel` and `git` packages.

    git clone https://github.com/DanFormerly/unwl.git
    cd unwl/packaging/arch
    makepkg -si

It installs `/usr/bin/unwl`, the desktop file that allows screenshots, and a systemd user service that is **not** enabled. To start it now and on every login (read [Security](#security) first):

    systemctl --user enable --now unwl

Remove it with `systemctl --user disable --now unwl` and then `sudo pacman -R unwl`.

If you used `install.sh` before, follow [Uninstall](#uninstall) first. Its files in your home directory take priority over the package's.

## Quick start

    unwl daemon &          # skip this if you enabled startup
    unwl status
    unwl pos
    unwl move 500 300
    unwl click

A healthy `status` looks like this:

    daemon:    running, cursor at 812 440
    injection: working
    watch:     12 of 12 input devices readable

## Commands

| Command | What it does | Needs daemon |
|---|---|---|
| `unwl daemon` | Run the background service (stays in the foreground) | |
| `unwl status` | Check the service, input injection and device access | no |
| `unwl pos` | Print the cursor position as `X Y` | yes |
| `unwl move X Y` | Move the cursor | yes |
| `unwl drag X1 Y1 X2 Y2 [l\|r\|m]` | Drag with a mouse button (default left) | yes |
| `unwl click [l\|r\|m]` | Click at the current position (default left) | yes |
| `unwl scroll N [h]` | Scroll N steps | yes |
| `unwl key COMBO` | Press and release a key combination | yes |
| `unwl down COMBO` | Press keys and leave them held | yes |
| `unwl up COMBO` | Release keys | yes |
| `unwl type TEXT` | Type text (US layout) | yes |
| `unwl ev 'NAME VALUE ...'` | Send raw input events | yes |
| `unwl screenshot FILE [X Y WIDTH HEIGHT]` | Save the whole desktop, or a region, as a PNG | no |
| `unwl windows [PATTERN]` | List windows | no |
| `unwl focus PATTERN` | Focus a window | no |
| `unwl wait PATTERN [SECONDS]` | Wait until a window exists | no |
| `unwl js CODE` | Run a KWin script and print its output | no |
| `unwl watch` | Print key and button events with the cursor position | no |

## Behaviour in detail

### Coordinates and `pos`

Coordinates are KWin's logical coordinates over the whole desktop. With display scaling they differ from physical pixels, and with several monitors they span all of them.

`pos` prints the last position KWin reported. The daemon's KWin script checks the cursor every 8 ms. If that script failed to load, `pos` shows `0 0` or an old value.

### `move`

The virtual device is a relative mouse, so unwl moves in steps: send a movement, read where the cursor landed, correct, repeat.

- Coordinates must be whole numbers. `1.5` and `10px` are rejected.
- It gives up after 16 steps, prints `unwl: stopped at X Y` and exits 1. This happens for points the cursor cannot reach, such as off-screen ones. The cursor stays where it stopped.
- Moving to the current position sends nothing and succeeds.
- Moving the physical mouse at the same time disturbs it.
- The daemon asks KWin for a flat acceleration profile on its virtual mouse. If that fails, there is no message, and `move` relies on its correction steps.

### `drag`

Moves to the start, presses the button, moves to the end, releases.

- If the start cannot be reached, nothing is pressed.
- If the end cannot be reached, the button is still released, wherever the cursor is, and the exit code is 1. The application sees a drop at that point.
- Ctrl+C during a drag stops the movement and releases the button before exiting.

### `click`

Buttons are `l`/`left`, `r`/`right` and `m`/`middle`. There is no double-click command; use `unwl click && unwl click`.

### `scroll`

Positive `N` scrolls up, negative scrolls down. With `h`, positive is right and negative is left. Each step is one wheel notch, sent about 10 ms apart. `0` does nothing. How far a notch moves is up to the application.

### `key`, `down`, `up`

A combo is key names joined with `+`, for example `ctrl+shift+t`. Keys are pressed left to right and released in reverse order.

Names are Linux input event names without `KEY_`, in any letter case: `a`, `1`, `f5`, `esc`, `tab`, `enter`, `space`, `backspace`, `up`, `pagedown`. The full `KEY_...` and `BTN_...` forms also work. The complete list is in `/usr/include/linux/input-event-codes.h`.

| Alias | Means |
|---|---|
| `ctrl`, `control` | `leftctrl` |
| `shift` | `leftshift` |
| `alt` | `leftalt` |
| `altgr` | `rightalt` |
| `super`, `meta`, `win` | `leftmeta` |
| `del` | `delete` |
| `return` | `enter` |

Edge cases:

- `+` is the separator, so a plus sign cannot be named directly. Use `shift+equal` or `kpplus`.
- Empty parts are ignored: `ctrl++a` is `ctrl+a`.
- An unknown name means nothing is pressed. `key` then prints `unwl: Invalid argument` twice (once for press, once for release).
- The virtual device only has codes below `0x113`. Higher codes, such as `BTN_SIDE` and some special keys, are silently ignored and the command still succeeds.
- Very long combos are rejected.
- Keys pressed with `down` **stay held after the command exits**, until `up` or until the daemon stops. If your keyboard acts strangely, release them (`unwl up ctrl+shift+alt+super`) or restart the daemon.

### `type`

- Handles printable ASCII, space, newline and tab.
- The whole text is checked first. If any character is unsupported (accented letters, emoji, carriage return), nothing is typed. The error shows the first unsupported byte, for example `0xc3`.
- `'a\nb'` types a backslash and an `n`. For a real newline in bash or zsh use `$'a\nb'`.
- It sends US key positions. With another layout active, the output differs (for example `y` and `z` swap on QWERTZ). Switch to US first.
- Caps Lock affects the result, as it would for real typing.
- Speed is roughly 60 characters per second.
- Ctrl+C stops between characters without leaving keys held.

### `ev`

Sends raw events using full names, as `NAME VALUE` pairs:

    unwl ev 'REL_X 10 REL_Y 5'
    unwl ev 'KEY_A 1'
    unwl ev 'KEY_A 0'

- Value 1 presses and 0 releases. Nothing is released for you.
- All pairs in one call are sent as one report, so send a press and its release in separate calls.
- If any name or value is invalid, nothing is sent.
- The string must be shorter than 256 characters.

### Interrupting and crashes

- During `key`, `click`, `type` and `drag`, Ctrl+C (SIGINT), SIGTERM and SIGHUP are delayed until keys and buttons are released.
- If one of those commands is killed with SIGKILL, the daemon notices and releases what it held.
- Keys held by `down` or `ev` are deliberately not released this way.
- When the daemon stops, its virtual device disappears, along with anything held on it.

### Running commands at the same time

All commands share one virtual device. Two running at once interleave their input, so run them one after another.

### `screenshot`

    unwl screenshot all.png                   # every monitor
    unwl screenshot part.png 100 200 640 480  # X Y WIDTH HEIGHT

- `X Y` is the top left corner of the region, in the same coordinates as `pos` and `move`.
- The image has one pixel per logical coordinate, so with display scaling it is smaller than the physical resolution.
- Without a region you get the whole desktop. Space not covered by a monitor is black.
- The mouse cursor is not included.
- The file is always a PNG, whatever its name, and an existing file is replaced.
- It only works with the program installed by `install.sh`, because KWin checks which program is asking.

### `windows`

Prints one window per line:

    * 1234<TAB>org.kde.konsole<TAB>build : bash
      5678<TAB>firefox<TAB>Example Page

The fields are process ID, window class and title. `*` marks the active window. Only normal windows and dialogs are listed, not panels, the desktop or pop-up menus. If nothing matches, it prints nothing and exits **0**.

### Patterns

`PATTERN` is a case-insensitive piece of the window title **or** class. It is plain text, not a regular expression or wildcard, and may be at most 256 bytes. An empty pattern matches every window.

### `focus`

Unminimizes and activates the first match in KWin's window list. That order is not "most recently used", so use a specific pattern when several windows could match. With no match it prints an error and exits 1.

### `wait`

Checks for a matching window about every 200 ms.

- The default timeout is 10 seconds. Decimals such as `0.5` work.
- `0` checks once. `inf` waits forever.
- Negative or non-numeric timeouts are rejected.
- It does not focus the window, and a window that exists may not be ready for input yet.

### `js`

Runs your code inside KWin, where `workspace` is available. Call `out(value)` to print a line.

    unwl js 'out(workspace.activeWindow.caption)'
    unwl js 'workspace.windowList().forEach(w => out(w.caption))'

- A runtime error is printed to standard output and the exit code is still **0**.
- A syntax error produces no answer. After about 3 seconds unwl reports it and exits 1; see `journalctl --user -b -g kwin`.
- Output sent after the script's main body finishes (from timers or callbacks) is lost, because the script is unloaded.
- The code can do anything KWin scripts can, so never build it from untrusted text.

### `watch`

Prints one line per press (`1`) or release (`0`) until you stop it:

    KEY_A 1 812 440
    KEY_A 0 812 440
    BTN_LEFT 1 900 120

The fields are name, value, cursor X and cursor Y.

- Key repeat, mouse movement and scrolling are not shown.
- Without a daemon it still runs, but the position is `0 0` or the last one saved.
- It only reads devices present when it starts (at most 64). Restart it after plugging one in.
- It reads every readable device, so it can include input that unwl itself injects.
- It exits with an error if no device is readable or all of them disappear.

## Exit codes and errors

| Code | Meaning |
|---|---|
| 0 | Success |
| 1 | The command failed (daemon not running, no match, timeout, unreachable point, unknown key) |
| 2 | Wrong usage: unknown command, missing argument, invalid number or button |

- `status` exits 0 only if the daemon is running **and** injection works. Device access for `watch` does not affect it.
- A command stopped by a signal exits the way the shell reports signals (130 for Ctrl+C).
- Extra arguments are ignored.
- Without a session D-Bus (for example under `sudo` or from a bare cron job), commands other than `watch` exit 1 with no message.

| Message | Cause |
|---|---|
| `daemon not running` | `pos`, `move` or `drag` without a daemon. Start `unwl daemon` |
| A D-Bus error mentioning `org.unwl` | Another input command without a daemon |
| `cannot start (already running?)` | Another daemon owns the name |
| `uinput unavailable (...)` | No write access to `/dev/uinput`; the daemon runs without injection |
| `KWin script failed to load` | Cursor position will not update |
| `KWin refused the script` | KWin did not load a window or `js` script |
| `script gave no answer` | Syntax error or KWin not responding |
| `Invalid argument` | Unknown event or key name, or injection is disabled |

## Scripting tips

Chain with `&&` so that input is not typed into the wrong window if a step fails:

    kwrite notes.txt &
    unwl wait notes.txt &&
    unwl focus notes.txt &&
    sleep 0.5 &&
    unwl type 'hello from unwl' &&
    unwl key ctrl+s

Check whether a window exists:

    if [ -n "$(unwl windows firefox)" ]; then echo "Firefox is open"; fi

Return the cursor to where it was (sh or bash):

    old=$(unwl pos)
    unwl move 100 100 && unwl click
    unwl move $old

## Using unwl from Python

unwl is a command-line program, not a Python module. To use it from Python, [install](#install) it and run it with the standard `subprocess` module. There is nothing to `pip install`.

Start the daemon first (`unwl daemon &`, or enable startup on login).

### A small helper

    import subprocess

    def unwl(*args):
        """Run one unwl command and return its output."""
        result = subprocess.run(
            ["unwl", *map(str, args)],
            capture_output=True, text=True, check=True,
        )
        return result.stdout.rstrip("\n")

Pass each argument separately. No shell is involved, so spaces and quotes in text need no escaping:

    unwl("move", 500, 300)
    unwl("click")
    unwl("type", "hello from Python\n")
    unwl("key", "ctrl+s")

If your script cannot find `unwl`, replace `"unwl"` in the helper with the full path, for example `os.path.expanduser("~/.local/bin/unwl")` (needs `import os`).

### Taking screenshots

    def screenshot(path, region=None):
        """Save the whole desktop, or region=(x, y, width, height), as a PNG."""
        unwl("screenshot", path, *(region or ()))

    screenshot("all.png")
    screenshot("part.png", (100, 200, 640, 480))

To capture a square around the cursor:

    x, y = map(int, unwl("pos").split())
    screenshot("cursor.png", (x - 100, y - 100, 200, 200))

### Reading the cursor position

    x, y = map(int, unwl("pos").split())

### Listing windows

    def windows(pattern=""):
        found = []
        for line in unwl("windows", pattern).split("\n"):
            if line:
                pid, cls, title = line[2:].split("\t", 2)
                found.append({"active": line[0] == "*", "pid": int(pid),
                              "class": cls, "title": title})
        return found

### Handling errors

With `check=True`, a failed command raises `subprocess.CalledProcessError`. See [Exit codes and errors](#exit-codes-and-errors).

    try:
        unwl("wait", "kwrite", 5)
        unwl("focus", "kwrite")
    except subprocess.CalledProcessError as e:
        print("unwl failed:", e.stderr.strip())
    else:
        unwl("type", "hello")

An exit code of 0 does not always mean something was found: `windows` prints nothing when nothing matches, and a runtime error in `js` is printed as normal output.

### Watching keys and buttons

`watch` runs until stopped, so read its output line by line instead of using the helper:

    import subprocess

    with subprocess.Popen(["unwl", "watch"], stdout=subprocess.PIPE, text=True) as p:
        try:
            for line in p.stdout:
                name, value, x, y = line.split()
                if name == "KEY_ESC" and value == "1":
                    break
        finally:
            p.terminate()

Read [Security](#security) first: `watch` sees every keystroke.

## How it works

- `unwl daemon` takes the name `org.unwl` on your session D-Bus and creates a virtual input device called `unwl` through uinput.
- It loads a small KWin script that reports the cursor position back over D-Bus whenever it changes.
- The position is kept in `$XDG_RUNTIME_DIR/unwl`, so reading it is cheap.
- Input commands ask the daemon to write events to the virtual device.
- Window commands and `js` load a temporary script into KWin directly, without the daemon.

The daemon leaves `unwl` and `unwl.qml` in `$XDG_RUNTIME_DIR`, and its KWin script stays loaded after it stops. A new daemon replaces them.

## Troubleshooting

**Injection is disabled.** Check `ls -l /dev/uinput` and `id`. Many setups use a udev rule like this, in `/etc/udev/rules.d/80-uinput.rules`:

    KERNEL=="uinput", GROUP="input", MODE="0660", OPTIONS+="static_node=uinput"

Then add yourself to the group with `sudo usermod -aG input "$USER"`, and reboot. This also lets **every program you run** read your keystrokes and inject input.

**`pos` is stuck, or `move` stops at the wrong place.** Restart the daemon. This is needed after KWin restarts.

**`unwl: command not found`.** Add `~/.local/bin` to your `PATH`.

**The service does not start on login.** Check `systemctl --user status unwl` and the journal. A daemon started by hand blocks the service from starting.

## Security

While the daemon runs, **any program in your user session can ask it to press keys and move the mouse** over D-Bus. There is no authentication, so this is easy to exploit. Stop the daemon when you do not need it, and use it at your own risk. If you need authentication, you will have to add it yourself.

Installing also lets **any program you run** capture your screen without asking, by running `unwl screenshot`. This does not need the daemon. Delete `~/.local/share/applications/unwl.desktop` to turn it off.

`watch` reads every keystroke, including passwords. Be careful where its output goes.

## Limitations

- KDE Plasma on Wayland only
- `type` assumes a US keyboard layout and handles ASCII only
- Input goes to whatever window has focus; it cannot be sent to a background window
- No absolute pointer device, double-click command or side mouse buttons

## Uninstall

    systemctl --user disable --now unwl
    rm -f ~/.config/systemd/user/unwl.service ~/.local/bin/unwl ~/.local/share/applications/unwl.desktop
    systemctl --user daemon-reload
    pkill -f 'unwl daemon'

## Related tools

[ydotool](https://github.com/ReimuNotMoe/ydotool) injects input through uinput on any compositor. [kdotool](https://github.com/jinliu/kdotool) manages windows on KDE. [xdotool](https://github.com/jordansissel/xdotool) does input and window control on X11; on Wayland it is limited to XWayland. [wtype](https://github.com/atx/wtype) types on Wayland compositors that support the virtual keyboard protocol, which KWin does not. unwl puts input, cursor position, window control and screenshots for KDE into one program.

## License

MIT

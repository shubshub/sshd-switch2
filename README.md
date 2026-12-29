# sshd for Switch 2

An SSH and SFTP server for a Switch 2 running kaiHEN. It lets you copy files to and
from the SD card from your PC, and start homebrew from the command line. Login uses
SSH keys only; there are no passwords. It listens on port **2222**, because the
Switch doesn't let homebrew use ports below 1024.

## What you need

- A Switch 2 with kaiHEN and hbmenu working.
- A PC with OpenSSH: `ssh`, `scp`, `sftp`, `ssh-keygen`. Windows 10/11, macOS and
  Linux all include it.
- The console and the PC on the same network.

## Install

1. Get `sshd.nro`: build it (see `BUILDING.md`) or take it from this repository's
   Releases. Put it in `sd/switch/sshd/` next to the `authorized_keys` template, then
   copy the `switch` folder from `sd/` to the root of the SD card. You should end up
   with `sdmc:/switch/sshd/sshd.nro` and `sdmc:/switch/sshd/authorized_keys`.
2. On your PC, make a key if you don't have one:
   ```
   ssh-keygen -t ecdsa
   ```
3. Paste the whole contents of your public key file into
   `sdmc:/switch/sshd/authorized_keys`, as a new line under the comments. That's
   `~/.ssh/id_ed25519.pub`, or `C:\Users\<you>\.ssh\id_ed25519.pub` on Windows.
   - Use one key per line, as a plain `ssh-ed25519 AAAA… comment` line.
   - Lines with OpenSSH options in front (`from=`, `command=`, …) are refused.
   - Ed25519 is the tested key type. ECDSA and RSA keys should work too.

## Start it

Open hbmenu (under kaiHEN, hold **R** while starting a game) and run **sshd**. The
first start takes a few seconds while it creates the console's host key
(`ssh_host_ecdsa_key.der`, kept on the SD card). Then the screen shows:

```
Listening on <console IP>:2222
Host key SHA256:…
```

If it says `No sdmc:/switch/sshd/authorized_keys yet`, step 3 didn't take; nobody can
log in until it does. Press **+** on the controller to quit.

## Or run it all the time, as a plugin

`sshd.nso` is the same server as a kaiHEN plugin. It starts with the console and keeps
running in the HOME Menu and in games, so you can copy files and read logs without
opening sshd first.

1. Do steps 2 and 3 of the install above: the plugin uses the same `authorized_keys` and
   host key.
2. Copy `sshd.nso` to `sdmc:/kaihen/plugins/`.
3. Restart the console and start kaiHEN again. `sdmc:/kaihen/plugin-status.txt` should
   then list `sshd: running`, and `sdmc:/switch/sshd/sshd-plugin.log` says what it is
   doing.

- **`launch` does not work in the plugin.** It has a process of its own, and homebrew
  starts in the game's. The sshd app still does it: with the plugin running, the app
  listens on port **2223**.
- **It takes about 5 MB of memory** for as long as the console is on, games included.
- **SSH is always open.** Anyone with a key in `authorized_keys` can reach the SD card
  whenever the console is awake and on the network.
- To remove it, delete `sshd.nso` from `sdmc:/kaihen/plugins/` (or its `sshd` folder there,
  which newer kaiHEN versions make) and restart.

## Connect

```
ssh -p 2222 switch@<console IP>
```

Any user name works; only the key is checked. On the first connection, ssh shows the
host key's fingerprint: check it matches the one on the console's screen.

### Copying files

```
scp -P 2222 myfile.nro switch@<console IP>:/switch/myapp/myfile.nro
scp -P 2222 switch@<console IP>:/switch/myapp/log.txt .
sftp -P 2222 switch@<console IP>
```

Paths are SD card paths: `/switch/...` is `sdmc:/switch/...`.

Or mount the SD card as a folder:

```
sshfs -p 2222 -o uid=$(id -u),gid=$(id -g) switch@<console IP>:/ ~/switch2
```

The console refuses to replace or delete a file that any program still has open. If that
happens right after writing it, a virus scanner or preview on the PC is often why: try again.
File times and permissions cannot be set; the console keeps its own.

### The built-in shell

`ssh` gives you a small shell, not a full one:

| command | does |
|---|---|
| `ls [dir]`, `cd [dir]`, `pwd` | browse the SD card |
| `cat <file>` | print a file |
| `tail [-f] <file>` | print the end of a file; `-f` keeps printing what is added, until Ctrl-C |
| `mkdir <dir>`, `rmdir <dir>`, `rm <file>`, `mv <from> <to>` | manage files |
| `launch <nro> [arg]` | start that homebrew when the session closes; sshd exits (app only) |
| `press <buttons>...` | tap buttons on a virtual controller: `press A`, `press L+R`, `press DOWN DOWN A` |
| `hold <buttons> <time>` | hold them: `hold R 5s` |
| `stick <left\|right> <direction> [time]` | push a stick: `stick left up 500ms`, or in percent, right and up: `stick right 70,-30 1s` |
| `buttons [time]` | show what the connected controllers send, with the codes that `press` and `hold` also take |
| `pad off` | remove the virtual controller now |
| `screenshot` | a JPEG of the screen: `ssh -p 2222 switch@<console IP> screenshot > screen.jpg` |
| `video [KB]` | the screen live, without sound: `ssh -p 2222 switch@<console IP> video \| ffplay -fflags nobuffer -flags low_delay -f mjpeg -` |
| `help`, `exit` | |

You can also run one command without a session, for example
`ssh -p 2222 switch@<console IP> ls /switch`.

**`press`, `hold` and `stick`** add a virtual Switch 2 Pro Controller, which stays until it has been
unused for a minute. Commands in different connections use the same one, so one can hold a
button while another presses more. Ctrl-C lets go. Do not use this in online games:
automated input can get a console banned.

The buttons are A B X Y L R ZL ZR PLUS MINUS UP DOWN LEFT RIGHT LS RS HOME CAPTURE C, and
LSL LSR RSL RSR for the Joy-Cons' side buttons. GL and GR have no name yet, because their
codes are not known.

**`video`** is 1080p at 14 to 24 pictures a second and up to 7 MB/s (MJPEG). It shows games and
homebrew, not the HOME Menu or what the system draws over a game. The number is the most KB
that one picture may take, 400 if left out: a lower one saves network traffic. While it runs,
the Capture button does nothing. On the HOME Menu, `screenshot` presses Capture instead and
deletes the picture from the album, which has to be on the SD card. The system call behind both was
found by [Chlorine](https://github.com/Ben216k/Chlorine) and
[SimpleStreamer](https://github.com/calbeeb/SimpleStreamer), now OunceDVR, which streams games
at 60 fps and more with sound, but needs its own patched kaiHEN files.

**`launch`** hands the console over to another NRO through the homebrew loader:
`launch /switch/myapp/myapp.nro`. sshd exits as soon as your session closes, and the
NRO starts. Run sshd from hbmenu again afterwards, or have your NRO start it when it
finishes.

## Good to know

- **scp may print `read remote "…" : End of file` after a download.** The file
  usually arrived complete; check its size or hash if it matters.
- **Up to 4 connections at once.**
- **It runs inside the game's process,** as all kaiHEN homebrew does. If the
  process crashes, kaiHEN takes you back to the menu.
- **A file that an app keeps open for writing cannot be read,** by `tail` or anything else.
  To follow your own homebrew's log, have it open the log, write and close it each time.
- **Logs:** `sdmc:/switch/sshd/sshd.log` records each start-up step, and
  `lastload.txt` records how the last homebrew it launched ended.
- **Security:** anyone whose key is in `authorized_keys` can read, change and delete
  anything on the SD card. Keep that file to your own keys, and use it on a network
  you trust.

## Source and licence

GPL-3.0-or-later. It's built on wolfSSL 5.9.4 and wolfSSH 1.6.0, both GPLv3 (see
`LICENSE` and `licenses/`). This repository is the source of sshd itself and its build
files; see `BUILDING.md`.

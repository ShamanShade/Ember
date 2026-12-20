# Ember Server on a PS4

The Ember server as a homebrew app for a jailbroken PS4 (GoldHEN). When the PS4 is on and the app
is open it hosts the chat; when the PS4 is off (or you start a game) your PC takes over by itself,
with the same accounts and messages.

It's **Ember Lite**: text chat only. While the PS4 hosts, these work:

- logging in with your existing accounts, and making new ones if sign-ups are set to *open*
- channels, DMs and their history, "is typing", the friends list (read-only)
- bans, IP bans, mutes, blocks and the word filter that you set up on the PC

These need the PC server, so they're switched off while the PS4 hosts: voice, video and screen
sharing, files, the website and mobile apps, groups, reactions, replies, edits, deletes, profiles,
avatars, friend requests, admin tools, and private channels (they're hidden). The app shows
"That isn't available while Ember runs on the PS4" if someone tries them.

## Setup (once)

1. **Install the app.** Download `Ember-Server-PS4.pkg` from the
   [Releases page](https://github.com/ShamanShade/Ember/releases/tag/ps4-latest) and install it
   with GoldHEN's Package Installer (or a remote package installer).
2. **Turn on GoldHEN's FTP server** (GoldHEN settings > Server Settings > FTP server). The PC
   uses it to move the chat to and from the PS4.
3. **Give the PS4 a fixed address** on your home network (your router's "DHCP reservation"),
   e.g. `192.168.1.50`.
4. **Forward port 55556 (TCP) to the PS4** on your router. Keep 55555 going to the PC.
5. **Tell the app where the PS4 is.** In `campfire_config.py` set `PS4_HOST = "192.168.1.50"` and
   push to GitHub, so the Windows app is rebuilt and your friends get it. The app tries the PS4 first,
   then the PC.
6. **On the PC, run the handover tool instead of the Ember Server window** (close that first):

       python tools/ps4_handover.py

   Leave it running (put a shortcut to it in your Startup folder). It runs the normal server
   whenever the PS4 isn't hosting. Your server options go after `--`, for example
   `python tools/ps4_handover.py -- --duckdns campfire-gh0st`.

## Every day

Open **Ember Server** on the PS4. It shows "waiting for the PC to hand over the chat", the PC
stops its server and sends the chat over, and then you get "Ember server is running on port 55556".
Everyone's app reconnects to the PS4 by itself within a few seconds.

When you close the app, start a game, put the PS4 in rest mode or switch it off, the PC notices
within about 5 seconds and starts its server. The PS4 saves a copy of the chat every 20 seconds while
people talk, so at most the last 20 seconds of messages can be missing on the PC. To lose nothing,
wait about 20 seconds after the last message before closing the app.

If the PC is off when you open the app on the PS4, the PS4 waits 90 seconds and then carries on
with the chat it had last time. If both then got new messages, the PC keeps its own and saves the
PS4's as `campfire.db.from-ps4`, and nothing is overwritten. Before each handover the PC also keeps a
backup, `campfire.db.before-ps4`.

## Building

GitHub builds the PKG on every change (`.github/workflows/build-ps4.yml`) and tests the same code on
Linux first (`tests/test_ps4_server.py`). To build it yourself on Linux with the
[OpenOrbis toolchain](https://github.com/OpenOrbis/OpenOrbis-PS4-Toolchain) installed: `make deps`,
run the toolchain's `src/modules/build-and-copy.sh`, copy `right.sprx` into `sce_sys/about/` and
`libc.prx` and `libSceFios2.prx` into `sce_module/`, then `make`.

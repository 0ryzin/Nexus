# NEXUS Multiplayer (0.9.10)

NEXUS has its own Multiplayer screen (Home shortcut bar › **Multiplayer**): host a session, find sessions on the
local network, or join a friend elsewhere with an invite code or an address. It is built on the NEXUS Engine's
network room (engine patch 0068).

**Status: implemented and unit-tested; not yet tested with a real game or between two real PCs.** See
"What has and has not been tested" below.

## How it works

Every player runs the game on their **own PC** with their **own copy of the same version**. NEXUS does not stream a
game. What travels between PCs is the traffic of the game's local-wireless / local-communication mode, carried by a
*room* in the engine (Lichii's ENet room protocol, UDP, default port 24872):

- The host opens a room (name, game, player limit, optional password). The host's own engine joins it too.
- Guests join the room by address and port. The room relays the game's local-play packets between members.
- Everyone then starts the game and uses its own local-wireless/multiplayer menu.

## Two separate problems

| | Local network | Remote (internet) |
|---|---|---|
| Finding the host | Automatic: the host sends a small UDP beacon (port 24881); other NEXUS list it while their Multiplayer screen is open | Invite code or address typed in |
| Reaching the host | Direct | Needs one of the options below |
| Works today | Yes (code complete, see testing) | Only with the options below; **nothing external is built into or paid for by NEXUS** |

### Remote options (be honest about what they need)

1. **Port forwarding on the host's router** (UDP 24872 or the port in the settings). Free. The friend joins with the
   host's public address (invite code or typed). Fails behind carrier-grade NAT (many mobile and some home ISPs).
2. **A VPN / virtual LAN** that you and your friends already use (e.g. a private WireGuard network). Free or paid by
   you. Treat the VPN address as the host address.
3. **Your own relay**: run the engine's headless `lichii-room` (built with `-DLICHII_ROOM=ON`) on a VPS or any
   machine with a reachable port. Everybody joins that address. This is the only option that works when nobody can
   forward a port. It needs a server somebody pays for or hosts; NEXUS does not provide or hide one. Relays can be
   saved in Multiplayer settings.
4. **STUN lookup** (optional, **off by default**): when on, asking for an invite code sends one packet to the STUN
   server shown in the settings (default `stun.l.google.com:19302`) to learn this PC's public address. That server
   sees this PC's address. STUN only discovers an address; it does **not** make a connection work through a strict NAT,
   and TURN (relaying through a third party) is not used.

## Compatibility

- Games are compared by **base Title ID** and **game version**. A missing game or a different version blocks joining
  with a clear message.
- A game is described as supporting local wireless only if its own metadata (NACP LocalCommunicationId) says so. That
  is what the game declares; it is **not a promise it works** in NEXUS.
- Online-only features (Nintendo Switch Online services) are not provided.

## Safety

- Beacons are at most 1 KiB, validated, sanitised, rate limited (20/s per source), capped at 64 sessions, and expire
  after a few seconds. The listed address is the packet's source address, never one written in the packet.
- Beacons and invite codes **never contain the password**. The password goes only to the room when joining, is kept in
  memory only (for reconnecting), and is never logged.
- Invite codes are length-limited, validated and expire (24 hours from the screen).
- Nicknames, session names and passwords are length- and character-checked in NEXUS and again in the engine.
- The listener runs only while the Multiplayer screen is open; beacons are sent only while hosting a *visible*
  session.
- Connection failures are shown in words (wrong password, full, version mismatch, no answer, kicked, lost connection).
  After a dropped connection NEXUS retries three times (switchable), then stops.

## What has and has not been tested

- Tested (automated): session manager against the test engine (two NEXUS instances host/join/wrong password/leave),
  compatibility rules, invite parsing incl. damaged/expired codes, beacon discovery over loopback UDP, malformed beacons
  and flooding, latency echo, STUN parsing against a fake server, the Multiplayer screen in a browser.
- Engine side: `src/tests/nexus/room_loopback.cpp` runs a real room on loopback (password check, member list, game info).
  It is compiled and run by CI; check the CI log.
- **Not tested:** two real PCs, a real game's local-wireless mode, routers/NAT, latency under real load, a real
  `lichii-room` relay, Linux/Windows interop. Do not read "implemented" as "works with game X".

## 0.9.11: the "name already used" / "Could not connect" bug

The engine's room accepts nicknames of 4–20 characters from `[ a-zA-Z0-9._-]` only, and answers any other
name (a 3-letter name such as "Tom", an accented letter, an emoji) with the same reply as a real name clash.
0.9.10 passed the profile name through unchanged, so those users saw "someone already uses that name" with
nobody else present. 0.9.11 turns the name into one the room accepts ("Tom" becomes "Tom_") and, when the name
really is taken (two PCs with the same user name), retries as "Name 2", "Name 3". The fake room used by the
tests now enforces the engine's rule, so the case is covered by `TestMultiplayerSameAndShortNames`.
Tested with the in-memory test room and loopback sockets only. **LAN with two real PCs and remote play remain
unverified.**

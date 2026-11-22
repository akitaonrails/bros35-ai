# Self-hosted online server (you + friends + bots)

A way to play 35-Player Battle with real people **without Nextendo Network**: one machine *hosts*, friends connect
to it over the internet, and bots fill whatever slots the humans don't. Because your own server accepts any login,
this sidesteps the `TokenParseError` (`0x80680002`) that Nextendo's game server returns to the Linux build.

This is a design + phased plan, not finished code. Status is tracked per phase below.

## Why the "host" model

The game already talks to a full NEX server + "eagle" relay for bot matches (`runtime/net/localnex.c`,
`runtime/net/bots.c`): login, matchmaking, lobby, round start/end, and the real-time match RPCs are all implemented.
Two facts shape the design:

1. **The bots are coupled to the game process.** `bots.c` drives the 34 bots from the running game's CPU
   (`rt_remote_waiting(Cpu *)`, `bots_hooks_init`) and reads live match state. A *dedicated, headless* server (no game)
   can't run them without a substantial rewrite of the bot AI to be self-contained.
2. **The in-process server already listens on real TCP sockets** (`start_listener`, `local_map_connect` →
   `127.0.0.1:<port>`). The game reaches it over WebSocket→PRUDP→RMC exactly as it reaches Nextendo.

So the cheapest architecture that reuses everything is: **the host runs bros35 normally** (its game + bots run as they
do today), binds those listeners to the network, and **friends join the host's match**, each friend taking a slot that
would otherwise be a bot. No bot decoupling, no headless referee. The host is one of the 35 players.

"Internet-hostable" = the host port-forwards (or uses a tunnel); friends point their game at `host-ip:port`.
A dedicated no-player headless server is a possible *later* architecture (needs bot decoupling); it's out of scope here.

## Pieces to build

### A. Client routing to a custom server  (joiner side)
- New setting `online_server = host[:port]` (`runtime/settings.{h,c}`, a field in the F1 → Gameplay → Online tab).
- When set, the joiner:
  - considers itself online without Nextendo — `net_online()` (`runtime/hle/offline.c`) and the menu must treat a
    custom server like being signed in;
  - routes the game's online host names to `host:port` instead of Nextendo. Today `nextendo_redirect`
    (`runtime/services/net.c:828`) maps Nintendo names → Nextendo IPs, and `local_map_connect`
    (`net.c:684`) maps `10.53.53.x` → localhost. Add a third branch: names → the custom server's address.
  - uses a **local identity** (any PID/token), as bot matches do when signed out (`acc.c` hands out
    `"bros35-local-match"`); the host accepts it. No Nextendo account needed.
- TLS: the custom server speaks plain WebSocket (like the local relay) **or** presents its own certificate. Simplest:
  plain, no TLS, on the relay/NEX ports (the local server already runs plain — `net_sock_plain`). `ssl.c`'s handshake
  already supports a no-TLS local path; extend "local" to include the configured custom server address.

### B. Host accepts remote joiners  (host side)
- A host toggle (setting `host_online = 1`, or a `--host` flag) that binds `start_listener` to `0.0.0.0` instead of
  `127.0.0.1`, and advertises the machine's reachable address in the relay/station URLs instead of `10.53.53.x`
  / `127.0.0.1` (`auth_login`, `secure_register`, `auto_matchmake` build these URLs).
- Accept N game connections on the NEX + relay listeners (the listener already spawns a thread per connection).

### C. Multi-client matchmaking + relay  (the core new work)
- **Identity:** assign each connected client a distinct PID and a player node (1..35). Today node 1 = the single
  player and bots are nodes 2..35 at `BOT_PID_BASE + i`. Make the first free node go to each real joiner; bots take the
  rest.
- **Lobby join:** a joiner's `AutoMatchmakeWithParam` must join the host's *existing* lobby rather than create a fresh
  35-bot one (`auto_matchmake`, `handoff_thread`). The host owns the lobby; each join emits a `3001` "player joined"
  notification to everyone and bumps the participant count; the round starts when the host starts it (or a lobby
  timer fires), with remaining slots as bots.
- **Relay forwarding:** this is the heart of it. The relay must forward each real client's eagle RPCs (InputKey,
  Attack, PopEnemy, ChangeTarget, UseItem, Dead, …) to every *other* real client, tagged with the sender's node.
  Today `local_relay_send_rpc` / `send_to_player` deliver bot RPCs to the one local player; generalize to a client
  list and cross-deliver. Bots keep generating RPCs for their slots (unchanged).
- **Match lifecycle:** SMB35 is peer-relayed — each client simulates its own game and reports via RPCs; the server is
  the relay + referee (round start/end, `MatchmakeReferee` protocol 120, already present). So the server does **not**
  need to simulate gameplay. It must agree one match clock / "GO!" across clients (currently the host's game drives it).

### D. Reliability / NAT
- Internet hosting needs the host's NEX + relay ports reachable (port-forward, or a tunnel like Tailscale/ngrok).
- PRUDP here rides a WebSocket/TCP stream (not UDP), so one forwarded TCP port per listener suffices; no NAT punch.

## Phases (each independently testable)

- **P1 — Joiner routing (client). DONE.** Piece **A**. `online_server = host[:port]` routes the game's online play
  to a self-hosted server with a local identity (no Nextendo account). Verified: with it set, the game resolves the
  game-server name to the configured address, connects to the host's port **plain** (no TLS), and begins the NEX
  WebSocket+PRUDP login there instead of Nextendo. The host side isn't built yet, so the login doesn't complete.
- **P2 — Host on the network. DONE.** Piece **B**. `host_online = 1` binds the game server + relay to all interfaces
  on fixed ports (42400 / 42401) and runs the host's match for joiners; the host's address is logged for friends. A
  joiner follows the host's advertised `10.53.53.x` station URLs to the host's ports. Verified: a separate client
  reaches the host on its LAN IP and completes the WebSocket + PRUDP SYN/CONNECT handshake with the real NEX server.
  Not yet: a joiner is merged into the host's lobby as a real player (that's P3).
- **P3 — Two real players + bots.** Build piece **C** (identity + lobby join + relay forwarding). First real
  multiplayer: host + one friend + 33 bots. Needs a second player to test.
- **P4 — Internet + more players.** Harden piece **D**, multiple joiners, reconnect handling, a friendly host UI.

## Testing reality

Real multiplayer can't be verified from a single machine — P3/P4 need a second player (a friend, or a second PC).
P1 is testable solo. Expect this to span several sessions.

## Risks / unknowns

- Whether the game tolerates a joiner whose match clock / "GO!" is driven by a remote host rather than itself
  (lifecycle ownership in `auto_matchmake` / `handoff_thread`).
- Desync between independently-simulating clients if any RPC isn't forwarded faithfully.
- The host's own game must keep running for the match to proceed (host = player); if the host leaves, the match ends.

## Handoff — build, run, and continue (P1 + P2 done; P3 next)

### Current state
- **P1 (joiner routing)** and **P2 (host networking)** are done and verified (see the phase list above). Everything
  is behind settings that default off, so a normal game is unchanged.
- Commits on this branch: the design doc, `Self-hosted server P1 …`, `… P2 …`, and the two "mark Phase N done".
- The **real Nextendo** online bug is unrelated and unresolved: Nextendo's game server answers the Linux build's
  login with `Authentication::TokenParseError` (`0x80680002`) even with a fresh token, while the same email login
  works on Windows. Pinning it would need a byte-level diff of the login the Windows build sends (the stock build's
  `LARECOMP_NEX_TRACE` dir dump excludes the login packet; a temporary build that includes it, on both OSes, would
  show the difference). Self-hosting sidesteps it entirely.

### Try P1+P2 today (needs two machines)
1. **Host:** F1 → Gameplay → Online → **Host a server** = on → start a 35‑Player Battle. `bros35.log` prints
   `hosting a server: <ip>:42400`. For internet play, forward TCP **42400–42401** to the host.
2. **Joiner:** F1 → Gameplay → Online → **Self-hosted server** = `<host-ip>:42400` → start a 35‑Player Battle.
   Today the joiner connects and completes the NEX handshake with the host, but is **not yet merged into the host's
   lobby** — that is Phase 3. `tools/selfhost/hostprobe.py <host> 42400` checks a host is reachable and handshakes.

### Build
- **Windows:** `docs/BUILD-windows.md` (MSYS2). **Linux:** `make appimage` (podman; `tools/linux/appimage.sh`),
  or the fast path used during this work — build only the executable in the container and repack the AppImage:
  ```
  podman run --rm --arch amd64 -v "$PWD:/src" -w /src localhost/bros35-build:amd64 \
    make -j"$(nproc)" B=build/linux/x86_64/game DEPS=/src/build/linux/x86_64/deps SHADERC=-lshaderc_shared \
    ARCH=x86_64 build/linux/x86_64/game/bros35
  ```

### Phase 3 — the multiplayer merge (code pointers, all in `runtime/net/localnex.c` + `bots.c`)
Today matchmaking is single-player: one real player (node 1) + 34 bots (`BOT_PID_BASE + 2..35`), the player owns the
lobby, and the relay delivers bot RPCs to that one player. To let real joiners take slots:
1. **Per-joiner identity.** `auth_login` sets single globals `g_player_pid` / `g_player_secure`. Make the server hold
   a list of connections; give each logging-in joiner a distinct PID and the next free node (1..35).
2. **Shared lobby.** A joiner's `auto_matchmake` must join the host's existing lobby (one `gid`) instead of creating
   a fresh 35-bot one; `handoff_thread` emits `3001` (player joined) to everyone and the bot count becomes
   35 − (real players).
3. **Relay forwarding (the core).** `relay_conn_thread` / `local_relay_send_rpc` / `send_to_player` deliver bot RPCs
   to the single player. Generalize to the connection list: forward each real client's eagle RPCs (InputKey 31,
   ChangeTarget 32, Attack 33, PopEnemy 34, UseItem 36, Dead 38 …) to every *other* real client, tagged with the
   sender's node. Bots keep generating for their slots (`bots.c`).
4. **Match lifecycle.** Agree one "GO!" / clock across clients (today the host's game drives it via `match_thread`).
   The bots are driven by the host game's CPU (`bots.c rt_remote_waiting`), so keep the host as a player.

### Testing P3
Full two-player play needs a second real game (host + friend). For solo iteration, grow
`tools/selfhost/hostprobe.py` into a synthetic joiner: after the SYN/CONNECT it already does, add `auth_login`
(protocol 10 method 6 — the local server accepts any token) and `auto_matchmake` (protocol 109), then open the relay
and assert the host forwards the host-player's RPCs to it. That exercises identity + lobby join + forwarding without a
second full client.

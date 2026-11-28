# bros35-server: our own online server

`bros35-server` is a dedicated server for 35-Player Battle. Players' games log in to it, it matches them together,
and their match runs through its relay. Bots fill every place nobody took, so a match always has 35 players, and
bots replay the players' recorded runs, so their tiles move. It needs no account and no game
files. It's a small C program (`server/`) with no libraries besides the system's, for Windows and Linux.

The game's own bot matches (Settings > Gameplay > Online > bros35 server left blank) run the same server code inside
the game, on this computer only: one copy of the server, so a match against bots plays the same at home and online.

## Running it

```
make server                          # build/server/bros35-server(.exe)
build/server/bros35-server           # listens on TCP 42400 (game server) and 42401 (relay)
```

On Google Cloud, in a Docker container: `server/cloud/DEPLOY.md`.

| Option | Default | |
|---|---|---|
| `--port N` | 42400 | the game server's port; the relay uses N + 1 |
| `--bind ADDRESS` | all | listen on one IPv4 address only (`127.0.0.1`: this computer only) |
| `--lobby-wait S` | 20 | seconds a lobby waits for more players before bots fill it |
| `--max-players N` | 34 | real players in one match (1 to 34; the 35th place is the server's own) |
| `--ghosts DIR` | `ghosts/` next to the program | where the players' recorded runs are kept |
| `--no-ghosts` | | no recorded runs: the bots wait at the start of their courses |
| `--no-log-files` | | log to the console only, not `logs/` (under systemd, the journal keeps it) |
| `--selftest` | | checks the built-in cryptography against published test vectors |

Tests only: `--bots-fast` (every bot is out within half a minute), `--bots-idle` (bots only stand in),
`--ghosts-always` (every match starts on a course with recorded runs), `--seed N` (the same dice),
`--course0 N` (the match's first course, world × 4 + stage − 5).

On a Linux machine without the rest of the build:
`cc -O2 -std=gnu11 -DNEXWIRE_CODEC_ONLY server/*.c runtime/net/nexwire.c -lpthread -lm -o bros35-server` (about 20 s
on a Raspberry Pi 4).

For players outside your network, open (port-forward) **TCP 42400 and 42401** to the server. To check from outside:
`python3 server/probe.py <address> [port]` does the game's first handshake and says whether the server answered.

Logs: `logs/` next to the program. Each run writes one file, the newest 10 are kept, and a new file starts past
64 MB. Recorded runs: one file per player per match, about 2 KB a minute of play, the newest 300 kept.

### On Linux as a service

`server/linux/install.sh` sets it up as a systemd service (tested on a Raspberry Pi 4 with 64-bit Ubuntu): copy
`server/` and `runtime/net/nexwire.c/.h`, build with the `cc` line above, then

```
sudo sh server/linux/install.sh ./bros35-server 192.168.1.0/24   # the network let in (ufw); "any": everyone
```

It runs as its own `bros35` user, sandboxed (`server/linux/bros35-server.service`), from `/opt/bros35-server`, with
its recorded runs in `/var/lib/bros35-server` and its log in the journal (`journalctl -u bros35-server -f`). The user
who ran the script may replace the program and restart the service without a password:

```
cp bros35-server /opt/bros35-server/bros35-server.new && mv -f /opt/bros35-server/bros35-server.new /opt/bros35-server/bros35-server
sudo systemctl restart bros35-server
```

More options go in `/opt/bros35-server/options` (that user's file too), read at every start:
`BROS35_OPTIONS=--lobby-wait 60 --max-players 20`, then restart the service.

To remove it: `sudo systemctl disable --now bros35-server`, then delete `/etc/systemd/system/bros35-server.service`,
`/etc/sudoers.d/bros35-server`, `/opt/bros35-server` and `/var/lib/bros35-server`, `sudo userdel bros35`, and the ufw
rule (`sudo ufw status numbered`, `sudo ufw delete <number>`).

### Traffic

Measured (2026-11-21, two players and 33 bots, 12 of them replaying runs; each connection's totals are in the log
when it closes): per player, the relay sent 28 KB in 850 messages and took 3 KB over the 100 s from joining to
leaving, about 2 kbit/s on average. The game server (login, matchmaking) carried about 6 KB in and 9 KB out per
session. The server used 0.14 s of CPU on this PC for the whole match, with a 6 MB working set.

Estimated, not measured: a match of 35 real players is the most a match can send. Each player sends about 3 messages
a second while playing (its input twice a second, its events), and the relay copies each to the other 34: about
3,600 messages a second, 1 Mbit/s of messages, up to 2.5 Mbit/s with the TCP/IP headers. A match with a few
players and bots costs about 10 to 20 kbit/s per player.

## Playing on it

In bros35: **F1 → Gameplay → Online → bros35 server** = the server's address (`host` or `host:port`). Then start a
35-Player Battle. Everything online goes to that server, in plain text (no TLS). It starts out as the default
server (`ONLINE_SERVER_DEFAULT`, runtime/settings.h); **Reset server** below the field puts it back. Blank: the
game's own bot matches, on this computer.

## How it works

The game speaks the protocols it spoke to Nintendo's servers: NEX (WebSocket → PRUDP Lite → RMC) for login and
matchmaking, then eagle (WebSocket, bit-packed packets) for the match. The server answers both.

- **One core** (`server/server.h`): the same files build the program (`server/main.c`: its options) and go into the
  game, where `runtime/net/localnex.c` starts the core on 127.0.0.1 the first time a bot match needs it: one player a
  match, no wait, the player's runs kept in the game's `ghosts/` folder, the log lines in the game's log.
  `runtime/net/bots.c` is the game's side of any server's match (below).
- **Login** (`server/nex.c`): every login is a new account (a fresh PID; inside the game, the player's own). Over
  PRUDP Lite the matchmaking connection carries no ticket and its WebSocket upgrade names nobody. The server pairs
  it with the oldest unclaimed login from the same address (a game opens it about 0.1 s after logging in).
- **Lobby** (`server/lobby.c`): the first player to ask opens a lobby; it takes everyone who asks until it's full or
  `--lobby-wait` runs out. **Each game is told it owns the lobby**, because that's the flow where a game drives its
  own way to the match: it hears each joining player (notification 3001), closes the lobby at 35, starts the round
  and goes to the relay. Being told someone else owns the lobby leaves a game stuck in "Matching…". The relay
  address goes out about 1 s after the matchmaking answer; a game drops it before then. A bros35 game says in its
  login how long its player waits for others (`bros35-match;wait=<seconds>`: the lobby closes when the first of its
  players' waits runs out) and, on Bot matches: Players only, `;players=1`: that lobby gets **no bots**. It waits for a
  second player however long it takes (the game stays on "Matching…", where the player can cancel), and at "GO!" the
  places nobody took are knocked out, so the battle is between the real players alone.
- **Match** (`server/match.c`): each game raises relay counter 0 as it arrives and takes the value as its player id.
  The counter starts at 35 − players, so real players get the last ids and bots get the rest. **The server is player
  0, the match's host**: it sends the bots' JoinMatch, AcceptMatch for each real player, AddPlayer for all 35 and
  StartMatch. No player's game has to host. Each player's messages go to the players it names (1025 everyone, 1024
  everyone else, or single nodes). If a player leaves mid-match, the others get a Dead on its behalf.
- **Bots** (`server/bots.c`): over the match the bots are knocked out, sooner when a player's enemies reached them
  (credited to that player). They target players and each other and send enemies. Once every real player is out,
  the rest goes faster down to one bot. Bots send no input. Their other messages still apply because of the game's
  remote-player waiting override (`runtime/net/bots.c` `rt_remote_waiting`), which skips a player whose input
  arrived in the last 1.5 s, so real players' messages stay in step with their input.
- **Recorded runs** (`server/ghosts.c`): the game plays another player back from that player's input and messages
  alone, frame for frame. So the server records every real player's run (the match's courses, then the player's
  messages from "GO!"), and a match mostly starts on a course there are runs of (25% + 10% per course with runs, at
  most 80%): its first courses are one run's, and bots replay the runs made on it (each run on up to three bots, the
  copies starting a moment later so they part ways). A copy, or a run past its first course, can die somewhere the
  recording didn't: only the games see that, in the bot's tile.
- **Spectating** (`runtime/net/bots.c`, `server/ghosts.c` `ghosts_watched`): after a knockout the game watches a
  player picked at random and moves on only once that player is out. With bots, most courses stand still. So the
  game prefers a course that moves, leaves one that stands still for another that moves, and moves on 1.5 s after
  the watched player is out. When it watches a bot that never had a run (each game names the player it watches,
  ChangeWatch), the server starts one of the match's recorded runs on it, and it knocks out a watched bot whose run
  is over. While a knocked-out player watches, the bots go out at half a match's pace instead of the fast finish.
- **The game's own message** (`runtime/net/bots.c`, `runtime/services/ssl.c` `relay_extra`): a game that sees a bot's
  Mario die in its tile without its Dead tells the server, with a WebSocket frame of its own written into its relay
  connection between two of the game's frames: eagle RPC 100 to node 0 (the server), with the bot's player id. The
  server then knocks that bot out, credited to a player whose enemies reached it lately. Only to a bros35 server
  (plain connections).

## Limits for the internet

- Connections: at most 1024 at once and 24 from one address (a game keeps three).
- Logins: at most 20 a minute from one address.
- Messages: the game server takes 100 a second per connection (bursts of 400, packets up to 64 KB), the relay 120 a
  second (bursts of 600, up to 4 KB). Past that, messages are dropped, and a flood ends the connection. A WebSocket
  upgrade has 15 s to arrive; a connection silent for 90 s is closed.
- The relay: a game gets in only with the token its lobby handed it. It may raise counter 0 once and must join as the
  id that gave it. Its match messages must carry its own player id, and the host's messages (AcceptMatch, AddPlayer,
  StartMatch) are refused from players. At most 6 enemies a second count toward the bots' knockouts. A tile-death
  report counts only for a bot that is replaying a run.

## Status

Verified on this PC with hidden game copies (2026-11-21), in scratch folders with a scratch runs folder:

- **The game's own bot match on the core:** login, lobby, the server-hosted start, a knockout credited to the player
  (the game's own KO count went to 1), the player's run kept (1014 frames). The next match started on that run's
  course with three bots replaying it: the exact copy went out where the run ended, the later copies played all of
  it and waited. With a run that only holds Right, all three copies' Marios walked into the first Goomba in their
  tiles, the game told the server, and the server knocked them out; the match went on normally.
- **Two players on the program** (with the limits above): players 33 and 34 and 33 bots, twelve bots replaying four
  runs. Both games saw the same three tile deaths at the same frames and reported them; the server took the first
  report of each. Recorded Deads, both players' runs kept, a bot won; nothing was dropped or refused.
- Earlier (same day): one player alone (34 bots, win screen with the player's name); two players seeing each other.
- Builds: the game on Windows; the program on Windows (clang) and Linux (gcc, in WSL) without warnings. Not built
  yet: the game on Linux, macOS, Android with the core inside.

## Next

1. **A stable account per install.** Every login is a new PID, so a player is someone new each session. The game
   could send a random id of its own (made once, kept in `user/`) with its login.
2. **A player who disconnects mid-match** gets a Dead said for it; eagle's node-removed notice could follow, once
   its layout is known.
3. **A name for the public address** (done 2026-11-27: the server runs on Google Cloud, `server/cloud/DEPLOY.md`,
   and the game defaults to its address, `ONLINE_SERVER_DEFAULT`). A dynamic DNS name would survive the address
   changing if the machine is ever stopped and started.
4. From the bot matches: check the course order past course 1 with a real run, and enemies a player sends into a
   replaying bot's tile (they could really knock it out).

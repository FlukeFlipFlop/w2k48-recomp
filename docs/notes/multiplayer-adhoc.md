# Ad-hoc multiplayer: the game's netcode contract

Owner note for ad-hoc multiplayer (stall ANOM-082). Layer: the game (01.04 eboot), from static analysis in task-66 (2026-11-10). V = verified in the decompile, I = inferred, NF = not found. Reference behaviour in Vita3K 01.04 (user run, 2026-11-10): lobby with an empty room list, Create Room -> ship select -> waiting for players.


Image: `build/game/eboot.elf`, APP_VER 01.04 addresses. Evidence = Ghidra headless decompile (read-only project,
output in `decomp/` next to this file) plus `arm-vita-eabi-objdump` of the eboot. Nothing was built or run.
Labels: **V** = verified in the decompile/disassembly, **I** = inferred (reasoning stated), **NF** = not found.

## 0. What the netcode is (read this first)

It is raw SceNet, but not hand-rolled by the game: it is **Sony's SCE-RT / Medius client library 3.05 (build 2012-03-21)
statically linked into the eboot** (strings `rt_socket`, `rt_comm`, `rt_msg_client`, `rt_cert`, `rt_crypt`, `rt_upnp`,
`rt_udp 3.05.201106222000`, `Compiled with SceRT Dme Version`, `NetUseDme/NetUsePeerToPeer/NetUseReliableUDP/NetInitialize/
NetHostPeerToPeer/NetConnect/NetJoin/NetLANFind*/NetSendAppMessage`). The game adds a "Unity" layer on top
(`UnityLocalLink`, `UnityLocalGameManager`, `UnityGameConnection`, `UnityLocalSubGameList`). No separately loaded module
(brief's STOP condition does not apply); the game imports no SceNetAdhocMatching (V, imports-eboot.csv).

Layers, bottom to top:

| Layer | Functions | Role |
|---|---|---|
| SceNet imports | stubs 0x813f1e30.. (imports-eboot.csv) | the only syscalls |
| `rt_socket` | 0x8138df4c..0x8138e97c (22 small wrappers), table installers 0x81376af8 / 0x81376c26 / 0x81376d56 | BSD-socket wrappers; one function table (0x819dfbe0) |
| `rt_udp` / `rt_comm` / DME | 0x8136xxxx - 0x813bxxxx (not decompiled in full) | reliable UDP, LAN find, DME messages, NetObject replication |
| Unity link | 0x81300000-0x81302c00 | `UnityLocalLink::Initialise` 0x813002a8, `Update` 0x81300484, game list 0x81308d10 |
| Unity game connection | 0x812fe000-0x813000bc | host / connect / join state machine 0x812fee80 |
| Race sync | 0x81225a..0x81229c76, caller 0x811bb674 | per-ship state broadcast |
| Connection keep-alive | 0x8130632e, 0x81306980 | "INET_KeepAlive" ping socket (separate from RT) |

The rt library has a global ad-hoc flag at **0x8153d534** (read by `FUN_81376aec`), set by three installers (V):
`FUN_81376af8` -> 0 (infrastructure), `FUN_81376c26` -> 1 (ad-hoc), `FUN_81376d56` -> unchanged (comm sockets only).
`FUN_813002a8` (UnityLocalLink::Initialise) picks by `obj[12]`: 0 = LAN/infrastructure, 1 = ad-hoc (2/3 = online/Medius).
When the flag is 1 the socket wrappers use `SCE_NET_SOCK_DGRAM_P2P` and a fixed vport.

## 1. Sockets

Constants from `vita-headers/include/psp2common/net.h`: SOL_SOCKET 0xFFFF, SO_BROADCAST 0x20, SO_ONESBCAST 0x800,
SO_NBIO 0x1100, SO_ERROR 0x1007, SO_TYPE 0x1008, SCE_NET_ADHOC_PORT 3658 (0xE4A). `SceNetSockaddrIn` layout used by the
code: `sin_len, sin_family, sin_port(be16) @+2, sin_addr @+4, sin_vport(be16) @+8`.

### 1a. rt_socket UDP socket (all RT traffic: LAN find, reliable UDP, DME) (V)
- Open: `FUN_813770ca` (table slot +0x08), case "UDP" -> `FUN_8138e184` -> `sceNetSocket("rt_socket", AF_INET 2, type, 0)` with
  **type = 6 (SCE_NET_SOCK_DGRAM_P2P) when `FUN_81376aec() != 0` (ad-hoc), else 2 (DGRAM)**. Never 10 (STREAM_P2P).
- Bind: `FUN_8138dfe2(sock, &port)` -> `sceNetBind`, `sin_addr = htonl(0)` (INADDR_ANY), `sin_port = htons(port)`,
  **`sin_vport = htons(0xE56)` (3670) in ad-hoc**; port 0 means "pick one" (then `sceNetGetsockname`). The port passed in is
  the one given to `NetUseReliableUDP` by `FUN_813002a8`: **0xE4A (3658) for ad-hoc, 0xE4B (3659) for LAN** (V).
  A fixed-port variant `FUN_8138df88` binds a given port with the same vport rule.
- Options set: `SO_BROADCAST = 1` (`FUN_8138df4c`, `setsockopt(0xFFFF, 0x20)`). **No SO_NBIO, no SO_RCVTIMEO in the UDP open
  path** (V, read all of `FUN_813770ca`). NBIO (`FUN_8138e656`, option 0x1100) is set on TCP sockets and on accepted sockets
  (`FUN_81377c1a`, `FUN_81377ef2`); callers of the NBIO thunk 0x8138df44 also include `FUN_8137713e/813772b6/813776b0`
  (slot methods not decompiled), so a UDP NBIO set elsewhere is possible but not seen (I).
- Send: `FUN_8138e248` = `sceNetSendto(sock, buf, len, flags 0, {AF_INET, htons(port), ip, vport 0xE56 if ad-hoc}, 16)`;
  `FUN_8138e8e8` = `sceNetSendmsg` with up to 8 iovecs and the same vport rule (the RT message path builds iovec lists, so
  **HLE `sceNetSendmsg` must be real**).
- Receive: `FUN_8138e1e2` = `sceNetRecvfrom(.., flags 0, &from)`, returns peer ip + `ntohs(sin_port)` (vport dropped).
  `FUN_8138e67e` = `sceNetGetsockopt(SO_TYPE)` then `sceNetRecv`/`sceNetRecvfrom(.., 0x800, flags = 2 MSG_PEEK)`; a negative
  result with errno 0x23 (BSD EAGAIN) is "no data" (returns 0) - this is the "bytes available" poll (slot +0x30).
- Errno: `FUN_8138e448` maps `*sceNetErrnoLoc()` as **BSD errno values** (0x23 EAGAIN, 0x24 EINPROGRESS, 0x16 EINVAL ...) to
  0xCFxx RT codes; HLE `sceNetErrnoLoc` must hold BSD numbers, not 0x8041xxxx.

### 1b. rt_socket TCP (online Medius only; not on the ad-hoc path) (V)
`sceNetSocket("rt_socket", 2, 1 (plain STREAM), 0)`, `SO_NBIO = 1`, `TCP_NODELAY` (level 6 opt 1) = 1, non-blocking
`sceNetConnect` (0xCF0F/0xCF0E = in progress), server: bind + `sceNetListen(backlog 0x20)` + NBIO accept. `rt_socket_is_connected`
(`FUN_8138e7b0`) uses `sceNetEpollCreate` + `EpollControl(ADD, events 3)` + `EpollWait(timeout 0)` + `SO_ERROR`.

### 1c. Keep-alive ping socket "INET_KeepAlive" (game code, runs in ad-hoc too) (V)
`FUN_81306980` (ValidateConnection): ad-hoc (`obj[12] == 1`): `sceNetSocket("INET_KeepAlive", 2, 6, 0)`,
`setsockopt(0xFFFF, SO_ONESBCAST 0x800, 1)`, `sceNetBind({htons(0xE4A) = 3658, any, vport 0})`. Infrastructure: type 2, port
`htons(0x1308)` (4872).
`FUN_8130632e` (MaintainConnection), once per update: `sceNetCtlCheckCallback`, `sceNetCtlAdhocGetState`, a
`sceNetRecvfrom(sock, buf, 0x100, flags 0x80 MSG_DONTWAIT, &from)` (own packets are discarded by comparing the source address with
`obj[0x84]` = `sceNetCtlAdhocGetInAddr`), and **every 10000 ms** a `sceNetSendto` of the text `"Adhoc - Ping - <ip>"` to
**255.255.255.255, port 0xE4A, vport 0x1309 (4873)**. Time source `FUN_81366db6` (ms). The ad-hoc state must report
`SCE_NET_CTL_STATE_IPOBTAINED (3)` or `ValidateConnection` returns before reading `GetInAddr` and the connection never becomes
"ready" (V: `if (state != 3) return`; `FUN_8138e5dc` returns 1 = "not connected" unless the ad-hoc state is 3).

### 1d. Epoll vs polling, threads
- **Polling, not epoll, for ad-hoc**: non-blocking `recvfrom`/MSG_PEEK/EWOULDBLOCK. Epoll appears only in `rt_socket_is_connected`
  (TCP) and in the DNS-resolver helpers `FUN_81306578/8130677c` ("DNSresolver", only for `obj[12] == 2`). (V)
- **No thread of its own**: none of the rt_* or Unity-link functions calls `sceKernelCreateThread` (the only creators in
  0x8135-0x813b are the generic game thread utilities 0x8135c52c/0x81365f28, unrelated). I/O happens inside the per-frame
  `UnityLocalLink::Update` (`FUN_81300484`, vtable slot +0x0C at 0x81517718) which calls `NetUpdate`. Which guest thread calls
  `Update` was **not traced** (NF).

## 2. Room advertisement and discovery (RT "LAN find")

- **Host side** (V): `FUN_813002a8` -> `NetUseDme`, `NetUsePeerToPeer` (installers above), `NetUseSecurity`
  (`FUN_8136e44a`, key block from `FUN_812fd9a2`), `NetUseReliableUDP(port 0xE4A ad-hoc / 0xE4B LAN)` (`FUN_8138f2f2`),
  `NetInitialize` (`FUN_813669b6`, app name 0x48 bytes from 0x8199a758, app id `FUN_812fd914`), then
  **`NetLANFindEnableExchange(1, FUN_81300562, 0)`** (`FUN_81367148`, log text "NetLANFindEnableExchange failed").
- **Client side** (V): `FUN_81308d10` (`UnityLocalSubGameList` refresh): ages the list, calls `NetSetDefaultLANFindParams`
  (`FUN_813674ea` -> `{type 1, ?, flags 3, ...}`), clears the two low filter bits in its find-parameter word (no app-id and no type filter),
  installs callback `0x81308866` and calls `NetLANFind` (`FUN_81367224`).
- **Broadcast address** (V for the address, I for the port): destination ip `0xFFFFFFFF` from table slot +0x38
  (`SYN_81378114`: `*out = 0xFFFFFFFF`) -> 255.255.255.255. The destination port word is not set by that slot; I infer it is the
  `NetUseReliableUDP` port (3658) plus the P2P vport 3670 (in Vita3K's `P2PSocket` that is host port 3658+3670 = 7328).
- **Request packet** (V for structure, I for exact byte order of TLVs): RT envelope = 2 bytes `class = 0`, `id = 0x19`
  (`FUN_81368d82`), body = `u16 LE total length (includes itself)` + TLVs, each `u16 LE type, u16 LE length, data` (the
  writer `FUN_8137943e` stores the low byte first). Request TLV `0x8001` = 0xA0-byte find header serialised by `FUN_813671a4`;
  optional `0x8002` = caller payload (<= 400 bytes, `FUN_81367224` rejects larger). Header carries version `0x03040000`
  (text `"3.04.0000"`, sprintf `"%d.%02d.%04d"`), a type word `6`, the app id (read through the pointer held in global `0x8153cb80`), the host name block (0x48 bytes
  of the NetInitialize name) and address/port words.
- **Reply** (V): host handler `FUN_81367878` (message id 0x19) answers through `FUN_813675ea` with **id 0x1A**, same TLV
  layout; TLV `0x8002` carries the **game-info blob returned by the callback `FUN_81300562`** (the callback reports size 0x16C,
  data at 0x8199FFCC). Client handler `FUN_81367a8e` (id 0x1A) parses the TLVs and calls the game callback with a
  0xBC-byte descriptor. Handlers are registered in `FUN_8136cae4` (`FUN_8137a1da(0x19, ..)`, `(0x1a, ..)`). Hosts only answer when
  the flag at global `0x8153cb9c` is 1 and the RT state word at offset 0x30 of the object pointed to by global `0x8153cb80` is 2.
- **Game-info blob, 0x16C bytes, native little-endian** (V; `FUN_812fd94a` is a bare `return`, so there is no byte swap):

  | Offset | Size | Field (log label) |
  |---|---|---|
  | 0x00 | 0x40 | GameName (C string) |
  | 0x40 | 4 | MaxPlayers |
  | 0x44 | 4 | NumPlayers ("PlayerCount") |
  | 0x48 | 4 | GameLevel (track) |
  | 0x4C | 4 | PlayerSkillLevel |
  | 0x50 | 4 | RulesSet (mode) |
  | 0x54..0x70 | 8 x 4 | GenericField1..8 |
  | 0x74 | 0xF8 | extended game info (the `UnitySetGameInfo` set: game class/type/ranked/version/location/host options, player list) |

  Built by `FUN_81300562` from the Unity game-info object (`FUN_812ff472`): copies 0x40 + 13 words + 0xF8 bytes.
  The 13 words' meaning beyond the log labels is I (the `Unity*Set...` key names exist as strings 0x4AE37C-0x4AE70C but their
  setter code was not traced).
- **Room-list entry** (V, `0x81308866`): 0x210 bytes per entry: `+0x000` blob (0x16C), `+0x16C` byte 0, `+0x170` index, `+0x174`
  u32 = 2, `+0x178` 0x18 bytes of the peer address struct (ip text at `+0x17C` 0x10 bytes, `+0x18C` port word: low 16 = port,
  high 16 = vport), `+0x1A8` = 1; the remaining space up to `+0x20F` is the 0x9C-byte "server info" later passed to `NetConnect`.
  An entry is de-duplicated by `(ip text, port word)`; the list capacity is `list[4]`; each refresh decrements a per-entry age byte
  and removes entries that were not re-seen (`FUN_81308d10`). The UI shows name, players, level (track) and rules (mode).
- The refresh cadence of `NetLANFind` was not found: `FUN_81308d10` has one direct caller, `FUN_81300826` (38 bytes, a
  Unity command thunk); the periodic trigger above it was not traced (NF).

## 3. Join handshake

State machine `FUN_812fee80` (`UnityGameConnection::Update`), state in `obj[8]` (V):
1. state 2 = **host**: `FUN_812fed62` -> `NetHostPeerToPeer` ("Attempting to host p2p game"), state 7 (waiting for clients).
2. state 1 = **connect**: `NetConnect` (`FUN_81366baa`) with the 0x9C-byte server info copied from the room-list entry
   (`obj+0xB1*4`), callbacks `RemoteClientConnectCallback`/`RemoteClientDisconnectCallback` (0x812ff65a.., log strings
   "RemoteClientConnectCallback: clientindex:%d"); state 7.
3. `NetConnectStatus` callback `FUN_812ff4b0`: status 1 and connection index != 0 -> "Successfully opened dme connection", state 3.
4. state 3 = **join**: `NetJoin` (`FUN_81366f2c`, "NetJoin: Attempting to join dme game"; "Successfully joined dme game").
5. Three named DME app messages registered by `FUN_812fec20`: `GameInfoMsg`, `ClientInfoMsg`, `InGameChatMsg` (handlers
   0x812ff864 / 0x812ff946 / 0x812ff9eb). Chat send path `FUN_812ff380`. Lobby start data (`LobbySessionTimer::SetRaceStartTime`
   "Host Set", `WOLobbyStateManager::SetMPSeed`, `ContentMatchMaker::DoWeOwnTrack`): strings exist (0x4B73A8, 0x4BAE60, 0x4B7340) but
   **have no code references** (the log calls are compiled out), so the race-start message, retries and timeouts were **NF in
   the functions examined (about 20)**.
- Timers that were found (V): keep-alive ping 10 s (section 1c); a 2.0 s heartbeat in the ship update (section 4). RT-internal
  retransmit/connect timeouts live in `rt_udp` (0x8138f336.. etc., decompiled but not read in full; NF).

## 4. In-race sync

- **Model: owner-authoritative state broadcast with dead reckoning. No lockstep, no input exchange.** Each peer simulates its own
  ship and publishes it; remote ships are interpolated from the last packet. Only two replicated "NetObject" types exist
  (`RACEINFO` `FUN_81226034`, `SHIPINFO` `FUN_81228ae8`, registered through `FUN_813a78b0/813a7a00`, update parameters
  `{100, 1, 0, 0x40}`): they carry slow data (name, team, skin, ship name, lap times, energy, rank, mode, track id). Per-frame
  motion goes through DME application messages. (V)
- **Sender** `FUN_81229c76(sender, shipIndex)` called every ship update from `FUN_811bb674(float dt, ship*, flags)` (V; param 1 is
  the frame `dt`: the same function accumulates `dt` into `ship[0x17ed]` and sends a heartbeat every 2.0 s):
  - Throttle `FUN_81229a1a`: time since last send = `ship.time(+0x1c) - last_sent_time(+0x188)`; returns 0 below `min_interval`
    (`sender+0x2F8`), forces a send above `max_interval` (`+0x2F4`), otherwise sends only when the dead-reckoned prediction
    (`FUN_811bb348`, pos + vel*dt) differs from the real state by more than the distance^2 (`+0x2E8`) / angle (`+0x2F0`)
    thresholds or the flag bytes changed. The threshold values come from the 0x28-byte params packet (below); their defaults
    were not found (NF).
  - **Update packet, 0x2C bytes, DME app message class 0x80** (`FUN_81225ade(buf, 0x2c, msgId, 0x80)`): `[0]=0x0C`, `[1]=0x2C`,
    `[2]=ship id`, `[4..0x1F]` 7 words (first = **sender race-clock timestamp, float seconds**, then position/velocity floats),
    `[0x20..0x29]` 10 bytes (packed orientation + flags), **`[0x26]` = per-ship 8-bit sequence number** (`+1` per packet, wraps
    at 0xFF). Destination: broadcast to all clients (destination word set to 0xFFFFFFFF), or to a specific client list via
    `FUN_81225b2e` when the room is not full-mesh.
  - **Params packet, 0x28 bytes, class 0x50**, sent once when `sender[0x30C]` is set: `[0]=0x0C`, `[1]=0x28`, `[2]=ship`, 7 words from
    `sender+0x2E8..0x2FC` (the throttle thresholds), 6 flag bytes (`+0x304..0x309`). Receiver `FUN_812296d4` stores them back.
    Chat, GameInfo and the weapon/pickup events (about 90 call sites of `FUN_81225ade` across 0x811xxxxx-0x813e1xxx) use class
    0x50; class 0x80 is used for the continuous state. I read 0x50 as the reliable class and 0x80 as the unreliable one (I; the
    flag byte is at `+4` of the send struct built by `FUN_81366fe8`).
  - Heartbeat: every 2.0 s a 8-byte message `{0x0C, 0x08, ship id, int ship[0x1b96]}`, class 0x50 (V).
- **Receiver** `FUN_8122950a(mgr, ?, packet)` (V): byte-swap pass (identity on this CPU), then **accepts only if the packet
  timestamp is newer than the stored one** (`slot.time(+0x1c) < pkt[4]`), stores `memcpy(slot+0x1c, pkt+4, 0x26)`, sets the
  "new data" flag (`mgr+0x15C+ship`) and records the clock offset
  `mgr[0x164+ship*4] = (local_race_clock - pkt.time) + 0.25 * missed_sequence_count` (`FUN_81236c40` = race clock). The
  `NetShipUpdatePacket: RX/EX` and `Dropped packet` strings are the debug text for exactly these counters (compiled out).
- **Packet rate**: at most once per ship update (per frame) of the owner, gated by `min_interval`; so up to the sender's frame
  rate, and at least every `max_interval` and every 2.0 s heartbeat (I for the absolute numbers).
- **Timestamps**: yes - sender race time in float seconds + an 8-bit sequence; no frame number.
- **Local `dt` on remote data: yes** (V in `FUN_811bb674`, remote-ship branch): the blend factor for the remote ship is
  `dt` accumulated since the last packet (`ship[0x1836] += dt`), used as `lerp(accum * 0.8)`, clamped to 0x3F4CCCCD (0.8) when the
  accumulator exceeds 1.0 s.
- **Peer-drop timeout**: NF. The Unity layer reports `kUnityCommandCode_GameUpdate, NetErrorConnectionLost`
  (`UnityLocalGameManager::Update`, `FUN_8130230c` "Detected NetError From Game Context") when RT raises it; the RT-internal
  timeout is in `rt_udp` and was not extracted.
- **30 fps vs 60 fps peers - can they desync the race? No lockstep exists, so there is no simulation state that both peers must
  reproduce and nothing to "desync" in that sense** (V by structure: every ship has exactly one owner that publishes absolute
  position/velocity/orientation with its own clock; the receiver only overwrites its copy). Effects that do depend on frame rate
  (I): the 30 fps peer sends at most 30 updates/s and its remote-ship blending uses a 2x larger `dt` per step, so the other
  peers see a coarser motion; weapon hits and pickups are reliable events decided by the owner, so they do not diverge;
  the sender uses its own race time (`ship+0x1c`) for the throttle, so a different frame rate changes only the send cadence.
  Whether the ship physics itself is frame-rate independent (a 30 fps ship flying a different line than a 60 fps one) was not
  checked, but that affects only that owner's own ship.

## 5. Peer validation

- RT level (V): the LAN-find reply header carries RT version `3.04.0000`, a type word 6 and the app id (`FUN_812fd914`, a language-
  and region-dependent value set once by `FUN_81258fa8` from `sceAppUtilSystemParamGetInt`, 19 cases, values 2..19 for
  `DAT_8153af4c`). The client filter bits are cleared by `FUN_81308d10` (`flags &= ~3`), so **no app-id/type filter is applied
  in the game list**; the remaining check in `FUN_81367a8e` compares `DAT_8153cb90` (find param[1], 0) with the reply field.
  `NetUseSecurity` installs a key block (`FUN_812fd9a2` -> 0x8199A7C0/0x8199A800); whether packets are encrypted in ad-hoc mode was
  not determined (NF).
- Game level: the game-info blob has a version field set by `SetGameVersion` (string 0x4AE4BC) and a "does the host own this
  track" check (`ContentMatchMaker::DoWeOwnTrack`, string only, no code reference). **No NpId, DLC or build check was found on
  accepting a peer in the functions examined (about 25).** The NP calls in the codebase (`sceNpManagerGetNpId` etc.) are in the
  online Medius login path.

## 6. Consequences for the HLE (summary of the verified requirements)

1. `sceNetCtlAdhocRegisterCallback` must return >= 0 and store the callback; `sceNetCtlCheckCallback` is called every update and
   must invoke it; `sceNetCtlAdhocGetState` must reach 3 (IPOBTAINED); `sceNetCtlAdhocGetInAddr` must return the local address
   (own broadcasts are filtered by comparing it).
2. `sceNetSocket(type 6)` + `sceNetBind` with vport 3670, `SO_ONESBCAST`, `SO_BROADCAST`, `sceNetSendto` to 255.255.255.255
   with vport, `sceNetSendmsg` with iovecs, `sceNetRecvfrom` with MSG_PEEK (2) and MSG_DONTWAIT (0x80), BSD errno via
   `sceNetErrnoLoc`. Vita3K's `P2PSocket` maps `port + vport` onto one host UDP port (3658 + 3670 = 7328; keep-alive 3658 + 4873).
3. `sceNetCheckDialogInit` (ADHOC_CONN mode) -> 0, `GetStatus` -> 2 FINISHED, `GetResult` OK (task-64).
4. A host and a client will show the room only if the broadcast request (class 0, id 0x19) reaches the host's port and the reply
   (id 0x1A, TLV 0x8002 of 0x16C bytes) returns.

## Sources

Prior-art search (public names only), done 2026-11-10:
- Web search "Vita3K PCSA00015 WipEout 2048 ad-hoc multiplayer compatibility": nothing on ad-hoc working in Vita3K for this title;
  Vita3K's only title-specific item is the 60 FPS patch (`Vita3K/Vita3K` commit 9e920bd); Team XLink wiki confirms the game has
  ad-hoc play (up to 4 players), no protocol detail. Checked: result titles/snippets only.
- Web search "Vita3K sceNetCtlAdhocRegisterCallback sceNetCheckDialogInit": vitasdk docs for `SceNetCheckDialog` (mode
  ADHOC_CONN = 1) and psdevwiki NIDs; a Vita3K compatibility issue (Downwell) reports a load loop on `sceNetCheckDialogInit/GetStatus`
  - the same class of symptom as ANOM-082. No implementation detail.
- Local tree (`Vita3K/vita3k`): `net/src/p2psocket.cpp` (port + vport folded into one host port; `SCE_NET_ADHOC_PORT` 3658),
  `modules/SceNet/SceNet.cpp:634` (P2P sockets), `modules/SceNetCtl/SceNetCtl.cpp:444` (`sceNetCtlAdhocRegisterCallback`),
  `modules/SceNetAdhocMatching` (unused by this game). Checked by reading.
- Not searched (Sony-proprietary): no public document describes the SCE-RT LAN-find wire format; everything above comes from this
  binary. No decompiled code or SDK text was sent to any service.

## Observed in runs (our runtime, two instances on loopback; tasks 67-70, 2026-11-11)

Layer: our runtime (net.c over host UDP on 127.0.0.2/.3, `--adhoc-addr`; at the time W2048_ADHOC_PEERS, since replaced by the subnet rule of task-72). Paced wall-clock runs.

- **Lobby -> room -> race works:** host CREATE GAME (the IME auto-accepts "WipEout(R) 2048"), joiner JOIN GAME, host
  START RACE, and a Combat race loads on both. The joiner has no ready or ship-select step.
  - Recipes: recipe_adhoc_host_race / recipe_adhoc_join_race, with NAV_RACE_DRIVE and NAV_RACE_LONG.
- **In-race traffic:** about 28 packets/s each way, following the wall clock, not the frame rate. The remote ship is
  visible and name-tagged on both screens. A 130 s race held without a dialog (run 3).
- **Unequal frame rates (A 60 fps, B 30 fps):** both stayed in the race, with 27-29 packets/s each way and no dialog.
  - This agrees with the state-broadcast model above.
  - Not assessed: remote-ship jitter.
  - B's packets were smaller (about 41 B vs 71 B average); cause unknown.
  - 120 fps is untested: run 4 failed on recipe timing at the welcome screen.
- **Peer drop:** when the host quit, the joiner left the race after about 3.4 s without packets (94 sends, 0
  received). That gives a peer-drop timeout of about 3-4 s (inferred from one run).
- **Cosmetic:** the room name's (R) renders as '*' in the list; not compared with Vita3K.

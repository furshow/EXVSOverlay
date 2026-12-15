# Changelog

All notable changes to EXVS Overlay. The release workflow (.github/workflows/build-release.yml) uses the
section of the released version as the release notes.

## [Unreleased]

## [1.7.0] - 2026-12-15
### Menu
- **The menu speaks your language**: English, Spanish, Simplified Chinese and Japanese, the one chosen in EXVS Launcher
  (EXVSLauncher.ini `Language`; with none chosen, the Windows language). Read when the game starts. Some technical status
  lines stay in English, and so does the log
- **Netcode tab**: every online option moved out of About into its own tab, grouped as Input delay, Connection,
  Frame timing and input lag, Advanced: very low ping, Replays and Diagnostics. Same options and ini keys; About keeps
  the version, updates and credits
### Online
- **Fixed delay is now Minimum delay** (Netcode tab, same key `net_delay_fixed=N`, 2..12). It used to hold that
  delay no matter what: 2 frames against a far rival froze the game for both. Now the delay never goes under N, but
  the ping, late inputs or a rival's overlay can raise it, up to `net_delay_max`, and it comes back down to N when it
  can. With N under 4 the battle starts at the game's 4 and goes down as the ping allows.
### Controls
- **Keep very short taps (off by default; Controls tab or `tap_latch=1`).** The game reads an Xbox-style controller
  once per frame, so a button tapped and released between two reads (a quick tap, a fast double press) never reached
  it. The overlay now checks the controller every 1 ms while the game reads it, and the game's next read gets every
  button that was pressed since the last one (and the highest trigger), once. Idea from ServerOmega's exvs2-client
  ("TapLatch"); own code.
- **Fresher stick and keyboard reads (off by default; Controls tab or `jvs_fresh_input=1`).** Arcade sticks and the
  keyboard reach the game through the loader's emulated arcade I/O board: each frame the game used the buttons read
  at the end of the previous frame. Now they are read again right when the frame starts, about one frame less input
  lag. If that extra read is ever slow (3 in a row or 10 in all over 3 ms) it turns itself off. The log says every
  60 s how long it took. Idea from ServerOmega's exvs2-client ("JvsFreshInput"); own code.
- **Fresher DirectInput sticks (off by default; Controls tab or `raw_input_pump=1`).** Sticks in DirectInput / PS
  mode reach the loader as window messages that waited for the game to handle them; now they are handed over right
  before each read. Idea from ServerOmega's exvs2-client ("RawInputPump"); own code.
### Live
- **Watch no longer stops about 10 seconds into the battle.** The Live Monitor ends a live that goes quiet, and the
  overlay sent nothing while it waited for the Live Monitor to catch up at the start. It now keeps sending empty
  frame messages 60 times a second, like a real cabinet. The log says why a live ended.

## [1.6.0] - 2026-12-13
### Menu
- **Shorter menu**: the long explanation under each option is now a small **(?)** next to it; the text shows when
  the mouse is over the (?) or the option (or the option is selected with the keyboard / controller)
### Display
- **Low latency present (on by default; only with Vsync off at game start; About tab or `low_latency=0`).** The game
  lets up to 3 finished frames wait to be shown; now it is 1, so the frame that read your input reaches the screen
  sooner whenever the PC or GPU falls a little behind. On the vkd3d-proton setup of these game folders it sets
  `VKD3D_SWAPCHAIN_LATENCY_FRAMES=1` before the game creates its swap chain (a value you set yourself is kept); on a
  swap chain with a frame latency object it uses `SetMaximumFrameLatency(1)` and waits on that object after each
  present (at most 17 ms; 3 timeouts in a row turn it off). The log says every 60 s how long Present takes.
  Idea from ServerOmega's exvs2-client ("LowLatencyPresent"); own code.
- **Late frame start (off by default; needs frame pacer; About tab or `late_frame_start=1`).** The loader waits for
  the next 60 Hz tick before showing a frame, and the game reads the pad right after: input to screen was always a
  whole frame (16.7 ms). Now the frame is shown as soon as it is ready and the same 60.000 Hz wait comes after it,
  so the next frame reads the pad right before its work: input to screen = the frame's work (a few ms). If the
  overlay's Present hook is ever missed it goes back to the old order by itself. The log says every 60 s how long
  the work took. Idea from ServerOmega's exvs2-client ("LateFrameStart"); own code.
### Online
- **Catch-up** (`catch_up=1`, off by default; needs frame pacer and delay from ping): after a hitch on this PC it runs
  a few frames behind and the rivals freeze on each of its inputs. It shows as more of the rivals' inputs in hand
  than usual; then frames get shorter (up to 25%, `catch_up_pct`) until it is back in step, at most 12 frames in one
  go (`catch_up_max`), and only while the next frames' inputs are already here (never predicts). It only starts after
  a long frame on this PC itself (the rivals' own delay changes also bring more of their inputs in hand). Idea from
  ServerOmega's exvs2-client StallCatchUp; own code.
- **Desync finder** (testers, `desync_finder=1`, off by default; needs delay from ping): every battle frame the overlay
  reads each unit's state (position, HP, action, speed...) and hashes it; overlays that both have it on compare their
  hashes four times a second in their own small datagrams (the game never sees them). The first frame that differs goes
  to the log with the units of both PCs. Also writes `DesyncLogs\battle-*.csv` (`desync_finder_file=0` to stop it).
  Read only. Idea from ServerOmega's exvs2-client DesyncFinder; own code.
- **Sub-frame sync (off by default; needs frame pacer and delay from ping; About tab or `net_subframe_sync=1`).**
  This PC and the rivals' overlays time each other's battle frames through the bytes of the game's own pings that
  the game never reads (a new v2 layout, only sent to a rival whose overlay says it reads it; older overlays keep
  the v1 bytes and the agreed delay). Each side measures D = its battle clock when a ping arrives minus the sender's
  clock when it left, and sends back the smallest D of the last 2 s; the clock offset is half the difference (the
  trip cancels out). The pacer then runs up to 1% faster or slower (59.4-60.6 Hz) until the battle frames start
  together, so neither PC waits on the other. The log says every 30 s how far apart the clocks were. Idea from
  ServerOmega's exvs2-client ("SubFrameTimeSync"); own code.
- **Short wait rescue (off by default; About tab or `net_rescue_ms=1..8`).** When a rival's input is a little late
  the game freezes a whole frame (16.7 ms) and only reads the network again in the next one. Now the frame first
  runs the game's own receive step again every ~0.25 ms for up to N ms; an input that arrives in that time keeps the
  battle moving. The log says per battle (and every 30 s) how many frames were rescued, how many froze anyway and how
  long the waits took. After 6 rescues in a row run out of time (the rival left, a load) it stops waiting until a
  frame has all its inputs. Idea from ServerOmega's exvs2-client ("ShortWaitRescueMs"); own code.
- **1 frame of delay at a very low ping (off by default; About tab or `net_delay_ultra_ms=26`).** Needs delay from
  ping and the short wait rescue. At 2 frames, when the ping (p95, minus the frame the rival takes to answer) stays at
  or under the limit, nothing froze and nothing changed the delay for 15 s, and no rescue timed out in the last 10 s,
  the delay goes to 1. Back to 2 when the ping goes 4 ms above the limit, 2 rescues time out within 10 s, frames
  freeze right after, or the ping asks for more; not again for 30 s, and not after leaving twice in a battle.
  `net_delay_fixed=1` still means 2. Idea from ServerOmega's exvs2-client ("UltraLowDelayRttMs"); own code.

## [1.5.0] - 2026-12-10
### Online
- **The delay now works in LAN / In Store battles** (EasyTier, Radmin). In those battles the game locks its own delay
  raise, and the overlay stopped there too: the delay stayed at 4 all battle (many frozen frames over EasyTier),
  `net_delay_fixed` was ignored and the ping wasn't measured (`delay 4..4`, `timed 0` in the log). Now the delay
  from ping and the fixed delay work there like in online battles. Matchmaking battles weren't affected
- **Connection bar** (on by default, `show_net=0` to hide it; movable like the FPS counter): one row per rival PC in an
  online battle with 4 bars, the ping in ms, the path (direct, relay or IPv6) and the rival's name from the card
  server (else Player N)
### Fixes
- **Early input send**: a game could crash at the start of a battle (`XINPUT9_1_0.dll+0x4333b`) when the game rebuilt
  its session in between. It now checks the session and its rival list first and turns early send off for that
  battle when they don't look right (early send is still off by default)

## [1.4.0] - 2026-12-09
### Live (experimental, public testing)
- **Watch a live battle** from the EXVS Launcher's Live page (launcher 1.9.0): the Live Monitor of this PC plays a
  battle that another player shares on the card server, with the game's own LIVE MONITOR screen. Everything runs in
  the overlay of the Live Monitor: no LiteMonitor needed to watch. A Live Monitor started to watch skips the I/O board
  check (battle in ~8 s from its start; 1-3 s when it is already open). A battle that is half over, or just ended,
  plays from its start.
- **1 on 1 lives**: with `live_broadcast=1` a 1 on 1 battle now also streams its frames (it only sent the awakening
  data, so watching it went back to the menu after the VS screen).
- **The end of the battle is shown**: frames go at most 2 s ahead of what the Live Monitor shows, so it no longer ends
  the battle 10 s early.
### Online
- **Delay down to 2 at the start of a battle.** The game starts every online battle at 4; with delay from ping on, it
  now also goes down from there to what the ping asks, one frame a second in the first 10 s, never below
  `net_delay_min` (now 2 by default, was 4). At the start it stops at 3; it goes to 2 only after the ping has asked for 2 for 15 s in a row
  with no frozen frame (a LAN test went straight to 2 and the first ping spike froze 10% of the first 30 s). Frames freezing right after a
  lowering keep it up for the rest of the battle; any raise in the battle stops the start lowering.
- **Early input send (off by default; About tab or `net_early_send=1`).** The game writes this PC's input in the
  battle step and sends it in a separate network update; when that update runs first, the input waited a frame.
  Now the same send runs once more right after the input is written (the game's own send loop: it only sends what
  each rival hasn't been sent). Only on the network update's thread, in an online battle. The log says every 30 s
  how many inputs left early.
- **Agreed delay (on by default; About tab or `net_delay_agree=0` to turn it off).** Each PC's delay is what keeps
  its rivals from freezing (its inputs leave that many frames ahead), so one PC at 2 against one at 5 kept the second
  waiting. Now every PC says the delay its ping asks for inside the game's own pings (bytes 17-23 of the `C1 05`
  chunk, which the game fills with stack leftovers and never reads; magic + checksum), and the target is the highest
  asked by it and its battle rivals in the last 2 s. 2v2 rooms end up all at the same delay. Rivals without the
  overlay send nothing and change nothing; pings to the Live Monitor are left alone.
- **Jitter in the delay margin (`net_delay_jitter`, 100 by default; 0 = off).** The margin adds that % of half the
  ping's spread (p95 - p50), at most 33 ms: a steady connection keeps its delay, one with spikes (Wi-Fi, mobile data)
  gets a frame or two more instead of freezing.
- **Path ping report (on by default; `net_report=0` to turn it off).** A minute into each online battle the ping
  measured to each rival (p50 / p90) goes to the card server of `config.ini` (`POST /ui/net/rtt`, from a helper
  process like the replay upload). The server learns per pair of players how fast the direct path and each relay
  are, and sends the next room of that pair the fastest way (e.g. Mexico - Argentina through the Santiago relay
  when it was measured faster than direct). Only the rivals' addresses, the ping and the cabinet serial are sent.
- **IPv6 between overlays (on by default; About tab or `net_ipv6=0` to turn it off).** About 3 in 4 cabinets that
  reached the card server did it over IPv6 (260 of 355 in its log, 2026-12-08). The game only speaks IPv4, so players
  behind a CGNAT or mobile data often go through the relay. When both PCs have a public IPv6 and this overlay, they
  tell each other their IPv6 address over the IPv4 path the game already uses, probe both paths four times a
  second, and the battle's datagrams go over IPv6 while it answers and isn't more than `net_ipv6_margin` ms (5)
  slower; the game still sees the rival's IPv4 address. IPv6 silent for 0.7 s, or slower by more than a frame for 3 s: back to IPv4
  (tried again after 10 s). Rivals without IPv6 or without the overlay play over IPv4 as before. Needs the agreed
  delay on (the overlays find each other by its mark).
### Display
- **Vsync off (off by default; About tab or `vsync_off=1`).** Present with sync interval 0: a frame shows as soon as
  it is ready (less input lag, the picture can tear). Only while the loader's 60 fps limiter is on
  (`FramerateLimit=True`), since without it vsync is what holds the game at 60.


## [1.3.3] - 2026-12-07
### Online
- **`net_delay_max` is 12 by default** (was 9). The delay only goes as high as the ping (or late inputs) ask, so
  nearby players see no change; long matches (South America <-> Mexico / US, 250+ ms) no longer hit the cap and
  freeze. Set `net_delay_max=9` to keep the old cap.
- **Fixed delay (off by default; About tab or `net_delay_fixed=N`, 2..12).** The same online input delay for the
  whole battle: set at the start, and put back if the game's own ramp moves it. In place of the adaptive delay and
  the delay from ping. Too low for the ping and the game freezes while it waits for the rival's inputs.
- **The delay log counts the rival PCs of the battle** next to the ones whose ping is timed, to check 2v2 rooms.

## [1.3.2] - 2026-12-07
### Online
- **Delay from ping holds a raised delay for 10 s.** After a raise (a late input or a higher ping, ours or the
  game's) it no longer comes back down for 10 s, so the delay doesn't bounce up and down; when the ping jumps a lot
  (3+ frames above the delay) a mid-battle raise is +2 at once.
- **`net_delay_max` is 9 by default** (was 8): a ~200 ms ping asks for 9 frames. Tested with a ~230 ms ping and
  5-10% packet loss (input redundancy on both PCs): frozen frames went from ~13% at 8 to ~3% at 9.
- **Frame pacer (off by default; About tab or `frame_pacer=1`).** Replaces the loader's 60 fps limiter
  (`FramerateLimit=True`) with a deadline clock: 60.000 frames a second with frame times within ~0.1 ms. The loader's
  limiter sleeps in 1 ms steps and loses its overshoot every frame, so each PC ran a little under 60, each by a
  different amount, and in lockstep the faster PC kept stalling for the slower one. After a long frame (loading) it
  starts again from then, with no burst of short frames.
- **Time sync (off by default; `time_sync=1`, needs frame pacer and delay from ping).** While the rivals' inputs
  arrive with no frame to spare, frames get up to 1 ms longer (`time_sync_max_us`) so both PCs settle at the same
  pace instead of one freezing now and then. Outside a battle it does nothing.

## [1.3.1] - 2026-12-07
(1.3.0 was tagged but never released: its build failed in CI.)
### Online
- **Adaptive input delay (on by default; About tab or `net_delay=0` to turn it off).** The game already raises the online input
  delay when frames freeze, but only after 8 of 180 frames stall, at most every 5 s, and it never goes back below 6.
  With this on it raises after 4 stalled frames, at most once a second, and may come back down to 4 after 5 s
  without a freeze (the game's own lowering rarely fires, though: with "Delay from ping" on, the overlay lowers it).
  Only numbers of the game's own logic change (inputs are tagged with their frame, so each PC can use it on
  its own). Tuning in EXVSOverlay.ini: `net_delay_min`, `net_delay_max`, `net_delay_stall`, `net_delay_raise`,
  `net_delay_lower` (frames); `net_delay_max` goes from 4 to 12 (default 8, each frame above is 16.7 ms more input
  lag, so raise it only for a far rival). It also stops the test-mode debug `keyDelay` from replacing the start delay (some
  setups had 8, 9 or 12 frames there, fixed for the whole match). Idea from ServerOmega's exvs2-client; own code.
- **Delay from ping (on by default; About tab or `net_delay_ping=0` to turn it off; needs adaptive delay on).** The overlay times
  the pings the PCs already exchange (also before the battle) and, at the start of each online battle, raises the
  delay right away to what the ping to the rival PCs needs (`1 + ceil(((p90 ping - 1 frame) / 2 + 8 ms) / 16.7 ms)`:
  LAN 2, 100 ms 4, 200 ms 7; only pings sent from 1 s after the battle frames start moving count, the last loading
  ones come back late) instead of waiting for the first freezes; later in the match it raises it too if the ping
  stays up for 2 s. It also brings it back down: the game's own lowering almost never fires (it skips as soon as the
  rival's inputs are all on time, so one hiccup kept a LAN battle at 8), so after the first 10 s the overlay lowers
  it by one when the ping asks for 2 frames less and nothing froze for 5 s (every 5 s at most, not below
  `net_delay_min`; if frames freeze right after a lowering it stays there for that battle). Never past
  `net_delay_max`. Raising and lowering are the game's own `inc` / `dec` of the delay, from the game's battle step,
  so each PC can use it on its own. Margin: `net_delay_ping_ms` (8).
  Idea from ServerOmega's exvs2-client; own code.
- **Input redundancy (off by default, About tab or `net_redundancy=1`).** In battle each input goes to the other PCs
  once, ~60 datagrams a second; when one is lost everybody waits for the game's retransmission (a freeze). With this
  on, every datagram with an input also carries the other inputs the other PC hasn't confirmed yet (also the ones between the game's own resends) (byte-for-byte
  copies of the game's own messages, which the receiver already drops when it has them), so one lost packet costs
  nothing. A few KB/s more upload (up to ~25 KB/s on a bad connection). Only the sending side changes, so each PC can use it on its own. **Keep it off on mobile data or a weak upload:** with high ping the game already resends each input several times and the copies on top can choke the connection (seen in testing: a match dropped). Tuning in
  EXVSOverlay.ini: `net_redundancy_copies` (8), `net_redundancy_ms` (250), `net_redundancy_bytes` (512). Idea from
  ServerOmega's exvs2-client; own code.
- `net_trace=1` writes a read-only per-peer traffic log, `EXVSOverlay_net.log` (for testing the netcode).

## [1.2.9] - 2026-12-04
### Online
- **The game no longer closes a couple of minutes after an online match on some PCs.** After the battle the game
  reads the first (or last) record of a results list without checking that the list has any; some players get it
  empty and the game closed (access violation at `vsac29_Release.exe+0x7C4F10`). The overlay patches that code so an
  empty list counts as "the record isn't mine", like any other list where you aren't first. With records in the list
  nothing changes. Works with the menu disabled too.

## [1.2.8] - 2026-12-01
### Sound
- **Game volume 0-100 and Mute in the new Sound tab.** It sets the game's own level in Windows (the same slider as
  the volume mixer), so music, voices and effects change together and other apps keep theirs. It is saved in
  `EXVSOverlay.ini` (`volume`, `mute`) and set again at every start, also with the menu disabled. Until you move it, the
  overlay leaves the level Windows remembers for the game alone.
### Live Monitor
- **The Live Monitor downloads its EXVS Fes posters and Information pictures.** The game keeps that data on the
  cabinet's `G:` drive. The loader only redirects `G:` / `F:` to the game folder when a file is opened, so making the
  download's temp folder (`G:/27/download/temp/...`) failed on a PC and nothing was downloaded. The overlay maps
  `G:` / `F:` the same way for the other file calls of the LM exe (make / check / move / copy / delete). It also opens
  the LM's `G:` files itself: the loader made a folder out of any file name without an extension (the download's
  progress file `temp0`), so the download could not start.
- **LM downloads at any hour.** The LM only started them when "now + 9 hours" was before the shop's closing time, so
  with no closing time set it fetched the posters only at night. A PC has no closing time: the overlay skips that check
  in the LM's download manager.
### Replays
- **Replays saved on your PC reach the card server.** The server only sees the replays of the Live Monitor on its own
  machine, so Class Match G and matches on another LM had no replay in Battle History. The overlay now sends the
  replays of `replay_store` and `29\replay_store` (last 7 days) to `<card server>/ui/rank/replay`. The server keeps one
  only when it belongs to a match of its history without a replay. Card servers without that address get nothing.
  About > Replays (`upload_replays=0`) turns it off. A replay holds the names and chip ids of its players.

## [1.2.7] - 2026-12-01
### Online
- **No more desyncs with players who use the community's "determinize" `XINPUT9_1_0.dll`.** The game uses the CPU's
  approximate `rcpps` / `rsqrtps` in 1280 places, and Intel and AMD return different bits; that DLL replaces them with
  exact 1/x and 1/sqrt(x). It has the same file name as the overlay, so installing the overlay removed it. The overlay
  now does the same replacement itself (About tab and log show its state; menu disabled too). Exes with a `.fpfix`
  section already have it but also turn FMA3 off, which changes a few math results; the overlay leaves FMA3 on, so players
  with the overlay (either exe) and players with the DLL all calculate the same. `fpfix_fma3=0` in `EXVSOverlay.ini` undoes
  that last part, to play with someone on a `.fpfix` exe without the overlay.
- **Results screen no longer stays up forever after an online (Class Match G) 1v1.** The game's end-of-battle step
  (`CSeqAcBattleSubFlow_Finish`) waits for one of its HUDs to report done, with no timeout, and after a WAN 1v1
  that HUD never does: no rematch, no menu, only a restart helped. When that wait lasts ~10 s the overlay lets
  the game go on (vtable slot of the lambda at RVA 0x1604528). Normal matches finish long before, so they don't
  change. Works with the menu disabled too.

## [1.2.6] - 2026-11-23
### Custom Training
- **NPCs work in every slot.** With an NPC (the game's CPU units, 9-digit ids) for you or one of the first 3 CPUs,
  the training bridge refused the whole setup: its check takes unit ids up to 99999999 plus its own 12 bosses. You and
  the first 3 CPUs kept the training's default units (RX-78s) while CPUs 5-10 got theirs. Once the bridge is ready
  the overlay raises that limit to 999999999 (in memory, bridge fn 0x9970).

## [1.2.5] - 2026-11-23
### Custom Training
- Works with the Mod Manager's **clone units**. The clone patch changes a game function that the training bridge
  checks byte for byte and then hooks (RVA 0x45F430, a unit id lookup), so the bridge refused to start (error 10).
  While the bridge starts, the overlay puts the original bytes back; once its hook is in, the clone code runs first
  (clone id -> original id) and then jumps to the bridge's hook. Clones keep working in every mode.

## [1.2.4] - 2026-11-22
### Replays
- Loads **M1kou**'s replay patch ("EXVS multi-function patch" 20261028) from `Replay\EXVSReplay.dll` when the EXVS
  Launcher put it there (Replays on every machine): every machine keeps the match replay, not only the elected one.
  The DLL is checked by SHA-256 before it loads; splitscreen copies 2-4 don't load it (they share the game folder).
  Its own input blocking stays off (the overlay does that). Thanks to M1kou.

## [1.2.3] - 2026-11-22
### Custom Training
- **Custom team cost**: the total team cost of each team (`TeamCost1` your team, `TeamCost2` the enemy team in
  `Training\training.ini`, 500-99000; 0 = the game's 6000). With team cost on, while a match runs the overlay turns
  the game's total (`*(exe+0x257A530)+0x44884`: remaining / total per team) into the picked one, also after a
  rematch; cost already lost stays lost. The changes are logged. Tried in game.

## [1.2.2] - 2026-11-22
### Custom Training
- **5 to 10 units**: 1v4 ... 4v1, 1v5, 3v3, and up to 1v9, 5v5 and 9v1, from the launcher's CPU slots 5 to 10
  (`Unit5..10` / `Cpu5..10` / `Ex5..10` / `Team5..10` / `On5..10` in `Training\training.ini`). The game's training
  list holds 4 units, so the bridge runs 4 and the overlay hands the match a copy of the list with 1-6 more entries
  (game 0x7A0774): each a copy of a CPU of the same team with that slot's unit, CPU behavior and EX. Three
  places made for 4 are adjusted while it's on: the battle log upload keeps 4 rows (it overflowed its stack and
  closed the game), the bridge's result screen keeps the first 4 rows, and the game's result builder skips the
  players its 4-row table doesn't have. The result screen shows you and the first 3 others; the rematch keeps all
  the units. Tried in game from 5 to 10 units (match, result screen, rematch).
- The bridge gets up to 2 of your CPUs and at least one enemy (the first ones, in slot order); the other CPUs are
  the extra units. With 3 CPUs or fewer, slots 5-10 can stand in for slots that are off.
- While extra units are on, a stack overrun or exception in the game is logged (where, and the call chain) before
  the game ends, to find any other 4-unit limit.

## [1.2.1] - 2026-11-21
### Custom Training
- **Any layout up to 4 units**: 1v1, 1v2, 2v1, 1v3, 2v2 and 3v1, from the launcher's per-CPU teams (`Team2..4` /
  `On2..4` in `Training\training.ini`; the old `Partner` key still works). The launcher's slots go into the bridge's
  4 positions with your CPUs first and the enemies after, so a 2v2 is the bridge's own; for the others the bridge
  runs its 2v2 and the overlay moves positions to the other team or takes them out after the bridge's setup and
  again before every rematch. The result screen gets made-up rows for positions taken out (on the team that has
  fewer than 2), and its 2-per-team check is off for those layouts. 1v2 / 1v3 without team cost keep the game's
  own training.
- **1v3 with team cost** now has the **result screen** and the **automatic rematch**, staying 1v3:
  - the bridge's result data wanted 2 players per team and gave up with 1 vs 3 (no result screen, back to the
    menu). In 1v3 those two checks are turned off in the loaded bridge (memory only, the file stays unmodified)
  - its rematch makes the match again from the training slots, with the teams put back as 2v2: a detour on the
    game's match restart (RVA 0x7A0710) moves the partner to the enemy team again right before
- **1v2 with team cost** now has the **result screen** and the **automatic rematch** too, staying 1v2:
  - the bridge's result data is made for 4 players (2 teams of 2, for the game's result builder). In 1v2 a 4th
    row is added for the partner that was taken out (a copy of an enemy's row with the partner's unit, on your
    team), and the bridge's check that every row got its place after the game's builder is skipped for it
  - its rematch waited for a finished result screen (phase 3, no errors); in 1v2 that check is off too, so a
    failed result screen still leads to the rematch. The partner is taken out again at the match restart
- When a 1v3 / 1v2 match with team cost ends, the bridge's finish state (and the rest of its rule state) is
  logged, so a failed result screen / rematch can be told apart.

## [1.2.0] - 2026-11-21
### Custom Training (EXVS Launcher)
- New: VS Training as a 2v2, 1v2 or 1v3, set up on the launcher's **Custom Training** page (your unit, partner
  and two enemies, CPU behavior and EX of each one, random stage, team cost). When it's on, the overlay loads
  `Training\training_bridge.dll` (aerial's 2v2 Training Extension 1.1 bridge, shipped unmodified by the launcher)
  inside the game and applies the launcher's settings from `Training\training.ini` whenever they change; the state
  goes to `Training\status.ini`.
- It checks the build instead of exact file hashes: any 1.13.30 client works (PE build stamp `0x69E2081B`),
  with or without other exe mods, as long as the two 2v2 code spots are untouched. Only the 2v2 patches of
  aerial's `isohook_2v2.dll` are applied; that DLL itself isn't loaded. No DLL injection, no administrator rights.
- Not in splitscreen copies or the Live Monitor. Runs even with the overlay menu turned off.
- Random EX: a new F / S / E is drawn for every match of a slot set to Random.
- Random unit by category (a cost or the bosses, from the launcher's `SlotPool<n>`): the overlay picks one for
  every match (the bridge only has one random list for all slots).
- **1v2** (partner off in the launcher): the bridge only runs 4 units, so it isn't loaded. The overlay applies only
  the player-count and gate patches (the game then builds you + 2 CPUs) and hooks the training builder to write the
  enemies' unit, EX and CPU behavior into those 3 slots. **1v3** (partner on the enemy team) adds the bridge's
  4th-unit patch, so the game builds 4 units, and the partner slot goes to the enemy team. Random stage works there
  too (a playable stage from the game's list, written into the training match like the bridge does). Start is
  hidden while that training runs. Switching from 2v2 to 1v2 needs a game restart once the bridge has been loaded.
- **1v3 with team cost** (experimental): the bridge runs its normal 2v2 (so its team cost, COST OVER, finish, result
  screen work) and a second detour, chained in front of the bridge's on the training builder, moves the partner
  slot to the enemy team right after the bridge fills the slots. The bridge's VS intro is off for it (its VS screen
  lines up 2 per side and the game crashed there), so switching between 2v2 and 1v3 with team cost needs a game
  restart; no automatic rematch yet. The bridge's finish / rematch state is logged when a match ends. 1v3 without
  team cost keeps the bridge-less path.
- **1v2 with team cost** (experimental): like 1v3, the bridge runs its 2v2 (team cost with the real unit costs,
  COST OVER, finish) and the chained builder detour then takes the partner slot out (4 units -> 3, the enemy
  slots moved down). Same limits as 1v3 with team cost: no VS intro, no automatic rematch, a game restart to
  switch from or to 2v2.
- During a 2v2 match the game doesn't see **Start** (keyboard key, XInput Start / `ArcadeStartButton`, DirectInput
  `Start` buttons of `config.ini`): the training pause menu is made for 1v1 and froze the game. Start works again
  when the match is over.
- When the bridge refuses to start, the 2v2 code patches are undone (the game stays a normal 1v1 instead of 1v2
  with default units). Bosses made playable by the Mod Manager get their boss bit back in memory only while
  the bridge checks the game.

## [1.1.0] - 2026-11-19
### Splitscreen (EXVS Launcher)
- When the game is started for one player of a splitscreen session (a `[split]` section in that player's
  `config.ini`), the copy only sees its own Xbox / XInput controller, as controller 1. The keyboard only
  reaches the keyboard player's copy, and controllers keep working while another copy has the focus.
- The card / coin buttons on a controller press the key for that copy only.
- The window isn't resized by the overlay there (the launcher tiles the windows), and only player 1's copy
  checks for updates. Log lines start with the player (`[P2]`).
- The overlay reads `config.ini` from the folder the game was started with (`vsac29_Release.exe "<folder>"`),
  like the loader does.

## [1.0.1] - 2026-11-14
### Controllers
- DirectInput controllers (arcade sticks in PS3/PS4 mode, e.g. Hori Fighting Stick Mini 4) now show in the
  controller overlay and work for the menu (Back + Start, navigation). They're read from what the game's
  loader already receives, with the PS3/PS4 button order (Square, Cross, Circle, Triangle, L1, R1, L2, R2...).
- New look for the arcade-stick controller overlay, in the style of fighting-game training modes: a rounded
  octagonal gate where the ball slides to each direction and leaves a fading light trail, and each button has its own
  colour (dim at rest, lit when pressed).

### Menu
- More details in `EXVSOverlay.log` when the mouse doesn't work in the menu (focus, cursor position, window size),
  to help with bug reports.

## [1.0.0] - 2026-11-14
First public release.

### Menu
- In-game menu drawn with Dear ImGui: **Insert**, or hold **Back + Start** on a controller for half a second.
- Works on DirectX 12 and on vkd3d-proton / DXVK.

### Display
- Game resolution (all SnowLauncher resolutions) and window size (all 24 SnowLauncher sizes), saved in
  `SnowLauncher.ini` so the launcher sees the same values. "Save and restart game" applies the resolution.
- Keeps the window size you chose. This fixes the game not going fullscreen when started from the launcher.
- Controller overlay (input display), Xbox controller or arcade stick style.
- Draggable FPS counter.
- Hide the battle HUD (**F9**). Based on HideUI (MIT, EXVS2OB-BGMTool contributors).

### Graphics
- AMD FSR 1 upscaling (EASU + RCAS) with a sharpness setting. Off by default; needs a game restart.

### Controls
- Arcade buttons: hold a controller button to press the game's Card or Coin key. These buttons can be hidden
  from the game.
- The game ignores your keyboard and controller while another window has the focus (browser, Discord, ...).
  On by default.
- The game ignores your keyboard, mouse and controller while the menu is open.

### Training (Client 1.13.30, Training / Practice only)
- Frame meter (startup, active, recovery, advantage).
- Hurtboxes, hitboxes and skeleton view.

### Updates
- Checks the releases of this repo when the game starts and installs the new DLL from **About > Updates**.

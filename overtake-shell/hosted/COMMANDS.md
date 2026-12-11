# Loopex hosted: the strings behind the transport buttons

Everything goes through `lx_hosted_set_param(h, key, val)` / `lx_hosted_get_param(h, key, buf, len)`, the same
strings `overtake-shell/src/ui.js` sends with `host_module_set_param` (`sp()`) and `host_module_get_param` (`gp()`).
Checked against `set_param` / `get_param` in `src/loopex.c` and the `spCmd(...)` call sites in `ui.js`.

Loops are numbered **0-15** in `cmd` strings (pad 1 = `0`), **1-16** in `webLoad` / `webSet`.

## Per-loop commands (key = `cmd`, val = `<name>:<loop 0-15>`)

| Button | set_param | What the engine does |
|---|---|---|
| select loop | `cmd` `sel:N` | `selTrack = N+1`. The per-loop knobs below act on the selected loop. `tap`/`odub`/`arm` also select it. |
| record / arm | `cmd` `tap:N` on an **empty** loop | Empty -> Rec now (ASYNC). In SYNC it waits for the next beat (`syncPend`). |
| stop recording (and play) | `cmd` `tap:N` while **Rec** | Rec -> Play, loop length = what was recorded (SYNC: rounded to bars). |
| pause / stop | `cmd` `tap:N` while **Play** | Play -> Pause. |
| play (resume) | `cmd` `tap:N` while **Pause** | Pause -> Play, restarting from Start (SYNC: on the next bar). |
| overdub | `cmd` `odub:N` on Play or Pause | -> Overdub. Again `odub:N` (or `tap:N`) while Overdub -> Play. `odub:N` while Rec = stop recording -> Play. |
| clear | `cmd` `clear:N` | Empties the loop (Undo brings it back). |
| undo | `cmd` `undo` (no index) | Pops the newest undo group, whatever it was (a clear, an overdub, a reset, ...). |
| mute / unmute | `cmd` `mute:N` | Toggles. |
| threshold-armed record | `cmd` `arm:N` | Toggles "armed": the loop starts recording when the input crosses `armThresh` (`set_param armThresh 0..1`). On an already filled loop it clears it first. |
| clone | `cmd` `clone:SRC:DST` | Worker copies the loop. |
| reset a loop's settings | `cmd` `reset:N` | Settings back to default, audio kept (undoable). |

There is no separate "play" or "stop" command: `tap` cycles Empty -> Rec -> Play <-> Pause, so a button that means
"play" must read the state first and send `tap:N` only when the state is Pause (or Rec). `ui.js` itself
predicts the next state, or re-polls `states` in SYNC mode where a tap may wait for its beat.

## Reading the state

* `get_param("states")` -> 16 characters, one per loop, `'0'+state`: `0` Empty, `1` Rec, `2` Play, `3` Pause, `4` Overdub.
  This is what `ui.js` polls for the pad colours (`pollStates`).
* Also 16-char strings: `mutes` (`'1'` = muted), `armed` (`'1'` = armed), `syncPend` (SYNC: `1` waiting to record on the beat,
  `2` waiting to play on the bar), `speeds`.
* Selected loop only: `v_state` = `Empty|Rec|Play|Pause|Odub`, `v_loopLen` seconds ("2.50", 0 until the take is closed),
  `v_takeTime` seconds of the running take / overdub, `v_bars` ("bars.beats"). `selTrack` = selected loop 1-16.
* `undoAvail` = `"0"` or `"<n>:T<loop> <what>"`, `undoMsg` after a pop. `cpu` = `"avg/peak"` percent of the block (reading resets the peak).
* `inSrcLive` = `1` when the chosen InSrc delivered audio this block, `0` when it fell back to Line.
* Unknown keys return -1.

## Loop knobs (act on the selected loop; send `cmd sel:N` first)

`v_volume 0..1`, `v_pan -1..1`, `v_filter 0..1` (0.5 = open; LP below, HP above), `v_pitch -2..2` (labelled Spd: tape varispeed, octaves), `v_clock -2..2` (labelled Pit: the pitch shifter, octaves, on the worker threads), `v_reverse Normal|Reverse`,
`v_start`, `v_end` (0..1), `v_sendA`, `v_sendB`, `v_sat`, `v_wowflut`, `v_decay`, `v_tilt`, `v_eqBass`, `v_eqPresFrq`,
`v_eqPresAmt`, `v_eqTreble`, `v_scatter`, `v_glitch`, `v_djReso`, `v_atk`, `v_rel`, `v_comp`, `v_clock`, `v_wear`,
`v_ph1mode`..`v_ph4mode` (`Off|Fwd|Bwd|Ping|Jump`), `v_ph1spd`.., `v_hvol2..4`, `v_hpan2..4`. Read back with `get_param` of the same key.
To set a knob of loop N without changing the selection: `webSet` = `"N:v_key:value"` (N is **1-16** here).

## Input and sync

* Record source: `inSource` = `Line|Master|S1|S2|S3|S4|M1|M2|M3|M4|Self`. Hosted: S1-S4 and M1-M4 are the host's 8 stems
  (the host decides which instrument each is; a missing stem falls back to Line, `inSrcLive` = 0), Line = the host's line input,
  Master = the host master (the mix of all instruments). `inputGain 0..1`, `inChan Stereo|Left|Right|Sum`.
* `syncMode` `ASYNC|SYNC` (SYNC records / starts on the host's beats and rounds to bars).

## Not transport, but the page will want them

* `webLoad` = `"N:P:<path>"` (N 1-16, P = 1 to play after loading): loads a 16-bit WAV into loop N. The path must start with `data_dir`.
* `session` = `save:K` / `load:K` / `delete:K` (K 1-64), `sessNames`, `sessStatus`: files under `<data_dir>/sessions/`.
* `punch` = `on:N` / `off:N`, `pfx` = `"pad:param:value"`, `webWatch` (any value, every ~2 s: keeps `live.json` coming), `webG` = `"key=value"`.
* `state` (get/set): the whole settings blob, newline-separated `key=value`.

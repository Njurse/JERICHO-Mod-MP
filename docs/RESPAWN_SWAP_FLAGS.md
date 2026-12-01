
## Respawn and car-swap rules (shared presets)

Do not hand-roll respawn or car-swap rules in a new mode. Pick a preset in the mode's row in `mp_mode.c` (the last four fields of `MP_MODE_DESC`) and override single flags only if you must.

```c
	MP_MODE_RESPAWN_P_ROUND, MP_MODE_SWAP_P_ROUND, 0, 0	/* respawnPreset, swapPreset, ruleOverrides, carSwap */
```

| Respawn preset | A wreck in a live round | Between rounds |
|---|---|---|
| `MP_MODE_RESPAWN_P_FREE` | respawn at once | respawn anytime, even at the result screen |
| `MP_MODE_RESPAWN_P_ROUND` | respawn at once | held until the next countdown (Fox n Hounds, Car Bomb Tag, Cops n Robbers) |
| `MP_MODE_RESPAWN_P_DELAY` | "Respawn in 5", then back on a road | held |
| `MP_MODE_RESPAWN_P_BETWEEN` | out, spectating, until the next round's countdown | held |

| Swap preset | Pause-menu car change |
|---|---|
| `MP_MODE_SWAP_P_ROUND` | saved, applied at the next respawn or countdown; instant while waiting, between rounds or benched (today's rule) |
| `MP_MODE_SWAP_P_FREE` | instant, anytime |
| `MP_MODE_SWAP_P_LOCKED` | refused while a round runs (role modes still save the role pick for next round) |

**Overriding one flag.** Set the bit in `ruleOverrides` and the descriptor's own field wins over the preset: `MP_MODE_OVR_RESPAWN` (`respawn`), `MP_MODE_OVR_DELAY` (`respawnDelayFrames`), `MP_MODE_OVR_HOLD` (`respawnHold`), `MP_MODE_OVR_SWAP` (`carSwap`). Example: a delay of 8 s is `MP_MODE_RESPAWN_P_DELAY, ..., MP_MODE_OVR_DELAY` with `respawnDelayFrames = 240`. A mode with no preset (0) uses its own fields, as before.

**Enforcement.** Nothing mode-specific is needed in the session. `MpModeRespawnPolicy`, `MpModeRespawnDelayFrames`, `MpModeRespawnHeld` and `MpModeCarSwapPolicy` answer from the preset, and `mp_spawn.c` (death, hold, pause-menu Respawn) and `mp_cars.c` (`MpChangeCar`, `MpCarSwapNowOk`) already ask them. The `MP_TEST_RESPAWN_POLICY` test lever still wins over everything.

**Host and server config.** A host or dedicated server can force a preset for a whole match, replacing the mode's own (overrides included). It rides the `JPMK` flags (`MP_MARK_F_RESP_*` / `MP_MARK_F_SWAP_*`, bits 3 to 7), so older hosts simply send nothing.
- In-game host menu: Host Game > Round Settings has **Respawn**, **Car swap** and **Leave car** rows ("Mode default" = the mode's own). They save to the `mp.ini` keys below; `allow_exit_car_<mode>` = `true|false` (empty = the mode's own) is the in-game twin of the dedicated server's `allow_exit_car`.
- In-game host, `mp.ini`: `respawn_preset_<mode>` = `free|round|delay|between`, `car_swap_preset_<mode>` = `round|free|locked` (`<mode>` = `foxhounds`, `bombtag`, `copsrobbers`; empty = the mode's own).
- Dedicated server JSON: `"respawn_preset"` and `"car_swap_preset"` with the same names (`null` = the mode's own).
- Only timer modes send `JPMK`, so a forced preset applies to those; Take a Ride is unchanged.

If you add a mode on the dedicated server side, nothing more is needed: `dedi/markref.py` carries the two preset ids and `tools/mode_check` checks C and Python agree.

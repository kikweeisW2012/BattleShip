# Online VS character select ignored the A button

**Date:** 2026-12-14
**Area:** decomp `mnplayersvs.c`
**Status:** FIXED (build passes; runtime not yet confirmed by the user)

## Symptoms

In Online VS character select the stick moved the hand cursor, but A did
nothing: the player could not pick a fighter, click the game mode, change
stock/time, or use the back area, so they could never get past character
select. Local VS and every other mode were fine.

## Root cause

`mnPlayersVSCheckPlayerKindSelect()` was changed for Online mode to stop the
HMN/CPU/NOT button from making the solo human seat a CPU. The Online early
return was placed before the range check and returned `TRUE` unconditionally.
`mnPlayersVSCursorProcUpdate()` tests
`mnPlayersVSCheckPlayerKindSelectAllPlayer(...) == FALSE` before running the A
action block, so in Online mode that check was always true. The A press was
consumed everywhere, and the follow-up calls (`mnPlayersVSSelectFighter`,
game mode, time/stock arrows, back) never ran. The stick path does not go
through that check, so the hand still moved.

## Fix

The Online branch now returns
`mnPlayersVSCheckPlayerKindSelectInRange(gobj, select_player)`: it consumes A
only when the hand is on the HMN/CPU/NOT button. Everywhere else it returns
`FALSE` and the normal A actions run again.

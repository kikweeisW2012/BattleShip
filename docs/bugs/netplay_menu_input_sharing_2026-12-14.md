# Online menus shared one pad between both players

**Date:** 2026-12-14
**Area:** `port/netplay`, `sys/netinput.c`
**Status:** FIXED (build passes; runtime not yet confirmed by the user)

## Symptoms

In online VS menus, player 2's pad moved player 1's cursor, and in character
select player 2 moved both hands (P1 and P2). The two windows acted like one
controller driving both apps. On same-machine pairing, both windows also read
the same local pad device (device 0), so one physical controller fed both
seats.

## Root cause

`ApplyPads()` ORed both pads into device 0 (`buttons | remoteButtons`) and
blended the sticks, so P2's inputs also drove P1. `syNetInputGetLocalPad()`
always read `gSYControllerDevices[0]`, so two windows on one PC both treated
the first pad as their own.

## Fix

- Menu relay maps each pad only to its own seat: host pad -> device 0,
  client pad -> device 1 on both machines. No OR, no stick blend.
- Same-machine pairing sets the client's local pad device to 1 and the host's
  to 0 (`syNetInputSetLocalPadDevice()`); LAN machines keep device 0.

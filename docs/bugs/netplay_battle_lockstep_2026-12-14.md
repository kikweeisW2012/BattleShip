# Online VS battle ran two separate games

**Date:** 2026-12-14
**Area:** port/netplay, `sys/netinput.c`, `sys/netpeer.c`
**Status:** FIXED (build passes; runtime sync not yet confirmed by the user)

## Symptoms

Two instances paired and walked the VS menus in step, but the battle did not
match. Fighters moved differently, items spawned differently, and the match
looked like two separate games with one controller feeding both windows.

## Root cause

Two defects compounded.

1. **No lockstep.** `syNetInputFuncRead()` published every seat for tick T
   and advanced at once. When the peer's frame for T was not staged yet, the
   remote seat was resolved as a *predicted* frame (the last confirmed one).
   Nothing ever corrected it, because the module has no rollback. Each frame
   in which one machine ran ahead of the other left that machine one tick of
   state away from its peer, and the error only accumulated.
2. **Asymmetric delay.** The online session started with an input delay of 2.
   `syNetPeerBuildPacket()` labels the sender's frame `tick + delay`, so the
   owner of a seat applied its own buttons on tick T while the peer applied
   the same buttons on tick T+2. Even with a perfect packet stream the two
   simulations were fed the same inputs on different ticks.

## Fix

- `syNetInputFuncRead()` now publishes the local seats, sends the tick, calls
  `syNetPeerWaitForRemoteTick()`, and only then publishes the remote seats.
- `syNetPeerWaitForRemoteTick()` pumps `recvfrom` (and resends every 5 ms)
  until the peer's frame for that tick is staged. The wait is bounded at
  500 ms per tick, so a dead peer logs `input wait timeout` instead of
  freezing the battle.
- The online session passes `kInputDelayFrames = 0`; the hold replaces the
  delay label, so both machines apply each seat's buttons on the same tick.

## Audit hook

A netplay layer without rollback must not allow predicted remote frames at
all. Any prediction it does allow is a permanent divergence. Also check that
the delay label is applied *only* by the sender, and that the receiver's own
local seat is delayed by the same amount.

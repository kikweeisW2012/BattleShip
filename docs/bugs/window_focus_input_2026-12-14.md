# Unfocused window still read the gamepad

**Date:** 2026-12-14
**Area:** `port/focus.cpp`, libultraship input
**Status:** FIXED (build passes; runtime not yet confirmed by the user)

## Symptoms

Two game windows on one PC both reacted to one controller, so the same stick
and buttons moved both instances at once. An unfocused window could still be
controlled.

## Root cause

Libultraship's SDL gamepad mappings read every connected gamepad for every
controller port (`GetConnectedSDLGamepadsForPort()` returns all pads unless
the port ignores them). `osContGetReadData()` therefore polled the pad in
both processes every frame regardless of which window had focus. The DXGI
focus handler only blocks game input when `gAllowBackgroundInputs` is 0, and
its default is 1, so unfocused windows kept reading input. The SDL2 focus
handler did not block game input at all.

## Fix

`port/focus.cpp` now blocks game input on `WindowFocusEvent` false and
unblocks it on true, using a dedicated block id with
`ControllerBlockGameInput()` / `ControllerUnblockGameInput()`. While the
window is unfocused, `ControlDeck::WriteToOSContPad()` returns early, so every
pad reads as neutral. Only the focused window accepts keyboard, mouse or
gamepad input.

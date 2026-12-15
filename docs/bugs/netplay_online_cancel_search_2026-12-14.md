# Online VS: cancel search and default rules

## Symptoms

- Online VS character select defaulted to Time mode with items on.
- There was no on-screen sign that matchmaking was running.
- The Back/B button could not stop matchmaking after a fighter was picked or after START was pressed: B only recalled the puck, and the START wait paused the cursor process so B did nothing.

## Fix

- Online VS entry now sets the transfer battle state to Stock mode, 3 stocks (stored value 2; the UI and battle stock count add one), no items (`item_toggles = 0`, `item_appearance_rate = nSCBattleItemSwitchNone`). `mnPlayersVSSetSceneDataOnline()` also clears the item fields explicitly.
- `mnplayersvs.c` loads `MNCommonFonts` and shows `FINDING PLAYER...` (animated dots) at the bottom-left of the solo Online CSS, switching to `PLAYER FOUND` once `port_netplay_online_is_paired()` is true.
- In Online mode, a B tap leaves character select immediately through `mnPlayersVSBackToVSMode()`, which calls `port_netplay_set_online_mode(0)` and releases the channel slot. The same B check runs while waiting for the peer after START.

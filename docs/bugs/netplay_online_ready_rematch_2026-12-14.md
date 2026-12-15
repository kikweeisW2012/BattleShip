# Online VS: ready status, peer loss, rematch queue

## Symptoms

- The online character select only reported `FINDING PLAYER...` / `PLAYER FOUND`; it did not show whether each player was ready.
- If the paired opponent left or closed the window, the remaining instance stayed paired to a dead peer and never searched again.
- Pressing Back after pressing START left Online completely instead of cancelling ready and unselecting the fighter.
- After a battle, leaving the results screen returned to an offline/local character select and kept old player state.

## Fix

- Matchmaking packets (same-machine channel slot offset 17, LAN relay byte 19) now carry a ready flag. `port_netplay_set_online_fighter()` sets local ready; `port_netplay_online_clear_ready()` clears local ready and fighter. `port_netplay_online_can_start()` requires both sides ready as well as both fighters and the shared seed.
- Online character select shows `YOU READY` / `YOU NOT READY` and `OPPONENT READY` / `OPPONENT NOT READY` on one line at the bottom edge (`y=219`), so the text is not hidden behind the player panels. While searching the line reads e.g. `FINDING PLAYER... YOU NOT READY OPP NOT READY`; the transient lost message reads `OPPONENT LOST SEARCHING AGAIN...`. The native `PRESS START` hint is hidden in online mode so it cannot overlap the status line.
- Paired peers are monitored: a cleared channel slot id, a changed peer id, or 180 frames with no channel heartbeat or LAN relay packet triggers `HandlePeerLost()`. It stops any online session, drops the pair, clears both ready flags, releases the dead channel slot, resets the local pad device to 0, and latches a lost event.
- On the lost event the CSS cancels a pending START wait, unreadies, resumes slot processes, shows `OPPONENT LOST` / `SEARCHING AGAIN...` for 3 seconds (animated dots), and keeps searching.
- Back/B after ready clears ready, cancels the START wait, resumes the CSS, and recalls/unselects the fighter. B on a selected-but-not-ready fighter recalls it; B with nothing selected still leaves Online and stops matchmaking.
- `port_netplay_end_online_battle()` turns off the battle transport but remembers an online return. The results screen exit (and the skip-results path) consumes that flag and calls `mnPlayersVSOnlinePrepareReentry()`, which starts a fresh Online search, sets the default 3-stock/no-item state, and marks players for reset so the old opponent and fighters are not kept.

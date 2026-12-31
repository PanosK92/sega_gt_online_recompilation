# Career cheats

The Cheats tab stores opt-in settings in the existing game section. Both new
switches and the season choice take effect on the next launch. The runtime
uses the same translated addresses for every supported region. Disc and save
validation are unchanged.

## Unlock everything

- `0x79ab0` builds Quick Battle and Time Attack catalogs for 29 manufacturers.
  The last list (index 29) is Chronicle. Setting each populated availability word at
  `0x416be4 + maker * 0x584` to 1 admits every entry exactly once. This
  exposes 164 factory cars and 11 Chronicle choices without changing the
  manufacturer's win counters, Gathering flags or Chronicle results.
  Opel and X add 11 unreleased cars to Career and Quick Battle.
- `0x1151b0` checks the prize mask at `0x4e4464`. Enable the 19 gated parts
  while the game builds the offer list, then restore the original mask.
  At `0x116ba0`, allow any higher Weight Reduction stage in the new shop.
  The installer at `0x4b579` applies all stages through the selected one.
  The game's engine and turbo compatibility checks still apply.
- `0x97be0` and `0x97ab0` read the same eight rotations at `0x425514`.
  Clearing each stock record's third word removes license and event
  restrictions on all 59 garage goods. Rotation, ownership and prices remain.
- The Official map constructor at `0x138990` and the Event Race menu at
  `0x137960` use active license `0x4e4332`. Give the selected season an S
  (5) or Champion (6) license and enable the final Champion stage at map
  offset `0x55`. Returning to the garage restores the earned license from
  `0x4e4331`. Current uses the season of the earned license.
- After a race, `0x69750` records the earned license in the replay and `0x69650`
  loads it back as the active one. Prize money (`0x129bc0`) and season records
  then used the earned license instead of the one raced. Keep the borrowed
  license in the replay, and restore the earned one at `0x135dfa` after payout.
- Only an improved First season finale win triggers promotion at `0x129112`.
  When the player borrows S before earning it, retain the old finale placing
  and clear the pending promotion on return from `0x128e40`. This lets them
  earn promotion later. While the cheat is active, skip the clearing of
  existing Champion placings at `0x13755e` on an earned promotion.

## Quick Battle car selection

- With Unreleased cars enabled, Opel (29) and X (30) follow Vemac (28).
  The full grid at `0x7bed0` uses four columns. The compact grid at
  `0x7d230` scrolls sideways with two rows per column. Both grids have room
  for only 29 maker IDs. The extra selections use the cursor as the result
  before the parent reads it. The compact draw at `0x87170` gets a private
  copy with two offscreen columns removed so the original animation, badges
  and arrows work without overwriting the count or phase.
- `0x8adb0` requests a private catalog through `0x79ab0`. In Quick Battle
  the two new makers use the same model lists as the Career shops. The
  retail table and Chronicle's list 29 stay intact. On return from a race,
  `0x8d280` recovers the maker for cars absent from the retail tables.
- Handpick opponents uses Watch's compact layout. `0x7d624` replaces
  Garage (98) with Exit (99). Y at `0x7d706` selects Garage and opens the
  original save dialog at `0x8b4f4`. The selector maps rows to saved cars
  at `+0x1ec`. Garage rivals skip Light Tuned as the player does at `0x88b68`.

## Unlimited money

The Xbox balance at `0x4e4328` uses hundredths of a credit. The original
`0x6ff40` caps it at 999,999,999 units, displayed as $9,999,999. Refill on new
Career and in the garage and shop menus. Saving retains the balance, purchases
and actual results. A separate save slot keeps the original balance available.

Run `--verify-launcher` for the settings and `--verify-champion-final` with
a configured disc for the original results, selectors, shop and cheat checks.

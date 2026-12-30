# Career cheats

The Cheats tab stores opt-in settings in the existing game section. Both new
switches and the season choice take effect on the next launch. The runtime
uses the same translated addresses for every supported region. Disc and save
validation are unchanged.

## Unlock everything

- `0x79ab0` builds Quick Battle and Time Attack catalogs for 29 manufacturers.
  List 30 is Chronicle. Setting each populated availability word at
  `0x416be4 + maker * 0x584` to 1 admits every entry exactly once. This
  exposes 164 factory cars and 11 Chronicle choices without changing the
  manufacturer's win counters, Gathering flags or Chronicle results. The
  existing Opel and X shops add 11 unreleased cars to Career.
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
- Only an improved First season finale win triggers promotion at `0x129112`.
  When the player borrows S before earning it, retain the old finale placing
  and clear the pending promotion on return from `0x128e40`. This lets them
  earn promotion later. While the cheat is active, skip the clearing of
  existing Champion placings at `0x13755e` on an earned promotion.

## Unlimited money

The Xbox balance at `0x4e4328` uses hundredths of a credit. The original
`0x6ff40` caps it at 999,999,999 units, displayed as $9,999,999. Refill on new
Career and in the garage and shop menus. Saving retains the balance, purchases
and actual results. A separate save slot keeps the original balance available.

Run `--verify-launcher` for the settings and `--verify-champion-final` with
a configured disc for the original results, selectors, shop and cheat checks.

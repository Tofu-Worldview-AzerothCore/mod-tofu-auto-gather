# mod-auto-gather

Fork of [mod-auto-gather](https://github.com/thanhtong89/mod-auto-gather) by thanhtong89, which gathers herbs, ore, and skinnable corpses as a player walks past, with no cast bar or loot window. This fork lets each character pick which nodes its minimap shows, and can add fishing pools.

<!-- screenshot: Herbs, ore, and fishing pools on the minimap (docs/mod-auto-gather.png) -->

- `.nodetrack <herbs|ore|fish|all> <on|off>` sets what the minimap tracks. `.nodetrack` alone shows the current choice.
- Casting Find Herbs, Find Minerals, or Find Fish turns that kind back on.
- Fishing pools show for characters who know Find Fish when `AutoGather.TrackFishing = 1` (off by default).

## Install

Clone into your AzerothCore source: `git clone https://github.com/Tofu-Worldview-AzerothCore/mod-tofu-auto-gather modules/mod-auto-gather`, re-run CMake, and rebuild. Copy `conf/mod_auto_gather.conf.dist` to `mod_auto_gather.conf`. Set `EnablePlayerSettings = 1` in `worldserver.conf` so each character's choice is saved.

Maintained for [Tofu Worldview](https://github.com/Tofu-Worldview-AzerothCore).

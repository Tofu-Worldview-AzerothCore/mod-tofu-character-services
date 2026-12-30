# mod-tofu-character-services

Lets players handle chores on their own characters that otherwise need a game master.

<!-- screenshot: The Character Services page (docs/mod-tofu-character-services.png) -->

- Name, race, and faction changes, moves to another account, and restoring deleted characters.
- Unstuck, leave combat, and a cooldown refresh in capital cities.
- Saved talent sets with glyphs and action bars, without a limit, a talent reset, and the talents of every set and every level 80 for characters of the same class.
- Character screen order (`.charorder`) and a shelf for characters past the screen's 10-character limit.
- `makechar`, a console and administrator command that creates a character with an exact look.

## Install

Clone into `modules/` of your AzerothCore source, re-run CMake, and rebuild. Copy `conf/mod_tofu_character_services.conf.dist` to `mod_tofu_character_services.conf` and set `TofuCharServices.Enable = 1`.

Requires core patch 0007 (character list hooks). Players use the services from a page in mod-forever-journal; without it only `.charorder` works.

MIT License. Part of [Tofu Worldview](https://github.com/Tofu-Worldview-AzerothCore). Character ordering is adapted from [Souicia/mod-character-order](https://github.com/Souicia/mod-character-order), and the `.charorder` menu style from [azerothcore/mod-npc-services](https://github.com/azerothcore/mod-npc-services).

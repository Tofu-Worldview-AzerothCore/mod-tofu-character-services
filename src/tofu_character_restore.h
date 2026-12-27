/*
 * mod-tofu-character-services: Restore Character.
 *
 * With worldserver.conf's CharDelete.Method = 1 the core keeps a deleted character's rows and only unlinks it: name and account move to characters.deleteInfos_Name and deleteInfos_Account, and deleteDate is set. A player gets such a character back here, for CharDelete.KeepDays days (0: forever). The core purges older ones, for good, only when the worldserver starts, so this file leaves expired ones out itself.
 *
 * What the core takes from a character at the deletion stays gone: guild, arena teams, group, calendar events, petitions, and GM ticket. The guild is made good at the first login after the restore, once: a character on a challenge joins the challenge guild (mod-challenge-modes), and any other gets the guild invite of the starter guild (mod-starter-guild) in its guild master's name and may decline.
 */

#ifndef TOFU_CHARACTER_RESTORE_H
#define TOFU_CHARACTER_RESTORE_H

#include "Define.h"

#include <string>
#include <vector>

class Player;

namespace TofuCharacterRestore
{
    struct Deleted
    {
        uint32 guid = 0;
        std::string name;
        uint8 level = 0;
        uint8 race = 0;
        uint8 gender = 0;
        uint8 playerClass = 0;
        uint32 secondsLeft = 0; // 0: kept forever
        bool nameTaken = false; // it comes back under a stand-in name and picks a new one at the character screen
    };

    void LoadConfig();
    bool IsEnabled();
    uint32 KeepDays(); // 0: forever
    std::string StatusText();

    // The deleted characters of the player's account that can still be restored, the last one deleted first.
    std::vector<Deleted> List(Player* player);

    // Works on the player's own account only, and answers on screen and in chat.
    void Restore(Player* player, uint32 guid);

    // Registers the player script (the guild at the first login after a restore).
    void AddScripts();
}

#endif

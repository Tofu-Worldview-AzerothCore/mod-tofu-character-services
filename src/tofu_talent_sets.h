/*
 * mod-tofu-character-services: saved talent sets.
 *
 * tofu_character_services_api.h is the way in for the Journal; everything else about talent sets lives in
 * tofu_talent_sets.cpp.
 */

#ifndef TOFU_TALENT_SETS_H
#define TOFU_TALENT_SETS_H

#include "Define.h"

#include <array>
#include <optional>
#include <string>
#include <vector>

class Player;

namespace TofuTalentSets
{
    // Whose builds a list holds, always of the player's own class. Account and Server also hold what every level 80 uses right now.
    enum class Scope
    {
        Character,
        Account,
        Server
    };

    struct Summary
    {
        uint32 ownerGuid;
        uint32 id;                      // the set's number for its owner; 0: what the owner uses right now
        std::string name;
        std::string ownerName;
        uint8 ownerLevel;
        std::array<uint32, 3> points;   // per tree, in the client's order
        bool active;                    // the player's active spec was last loaded from or saved to it, and still matches; Server: it has these talents
        bool canDelete;
        std::vector<std::string> otherNames;    // Server: what the later builds with the same talents are called
    };

    struct Talent
    {
        uint32 id;                      // Talent.dbc
        uint32 rank;                    // 1 = first
    };

    void LoadConfig();
    bool IsEnabled();
    std::string StatusText();
    uint32 LoadCost();
    uint32 ResetCost();
    std::optional<uint32> DualSpecCost();   // nothing when it is not offered
    uint32 DualSpecLevel();

    // Server shows equal builds once, as the first one, sorted by name.
    std::vector<Summary> List(Player* player, Scope scope);

    // The name of the build the active spec has, empty when it has none or its talents have changed since.
    std::string Equipped(Player* player);

    // One build's talents, of any character of the player's class (id 0: what it uses right now); empty when there is none.
    std::vector<Talent> Describe(Player* player, uint32 ownerGuid, uint32 id);

    // The glyph spell of each slot of one of the player's own sets, 0 for an empty one; no other build has glyphs.
    std::vector<uint32> Glyphs(Player* player, uint32 ownerGuid, uint32 id);

    // Each answers on screen and in chat, and refuses what it cannot do. An empty name is "<character> <points>/<points>/<points>".
    void SaveNew(Player* player, std::string const& name);
    void Load(Player* player, uint32 ownerGuid, uint32 id);
    void Copy(Player* player, uint32 ownerGuid, uint32 id);
    void Reset(Player* player);
    void LearnDualSpec(Player* player);    // the class trainers' Dual Talent Specialization, at their price
    void Overwrite(Player* player, uint32 id);
    void Rename(Player* player, uint32 id, std::string const& name);
    void Delete(Player* player, uint32 ownerGuid, uint32 id);

    // Registers the player, pet, and world scripts (delete with the character, sync at logout, pet talents on summon, startup purge).
    void AddScripts();
}

#endif

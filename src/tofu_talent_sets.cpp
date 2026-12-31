/*
 * mod-tofu-character-services: saved talent sets (the Journal's Talents page).
 *
 * A set is a snapshot of the active spec: talents (talent id and rank), glyphs, the 144 action buttons, and, for a
 * hunter, the talents and action bar of each pet that was out when the set was saved or synced. Loading a set rebuilds
 * the active spec from it, free of the stock reset cost; the other dual spec is never touched.
 *
 * The load follows Player::ActivateSpec (the dual spec switch) and Player::resetTalents in the core, and adds guards so
 * nothing from the tree being left carries over:
 * - refused for bots, when dead, in combat, in a duel, in a battleground or arena, on a flight path, in a vehicle, while
 *   mounted (dismount first), and for an Iron Man character; a pet put away by a teleport is unslotted;
 * - the pet, totems, guardians, and charmed units are sent away (a hunter calls the pet back; a warlock resummons);
 * - every positive aura the player cast from a spell, talent, or glyph that the new set does not have is removed from
 *   the player and from every group member and their pets on the same map, and so is every positive aura they
 *   triggered; with ClearOwnBuffs (default on) every other positive, non-passive aura from the player's own spellbook
 *   spells is removed too, because talents change a buff's strength when it is cast (Improved Power Word: Fortitude
 *   and the like), except the player's own stances and forms; negative auras (Forbearance, Weakened Soul,
 *   Hypothermia, Sated, Exhaustion) always stay;
 * - what the player keeps on all the time (presence, aspect, paladin aura, tracking, Trueshot Aura, a talent's form) is
 *   cast again at the end when the new set still has it, so it stays on at the new talents' strength;
 * - an offhand that only Titan's Grip or a shaman's Dual Wield allowed is put back on when the new set allows it; with
 *   full bags the core mails it at the reset, and the player is told;
 * - the player's single-target auras on others, Righteous Fury, and form bonuses are cleared as ActivateSpec does;
 * - mana and the current power go to 0, as a dual spec switch does;
 * - the cooldown-reset talents listed in CooldownOnLoadSpells (Cold Snap, Readiness, Preparation) start their
 *   cooldown when the new set has them, so a swap cannot be used to reset cooldowns spent under another set;
 * - other cooldowns are never reset (the core tracks them by spell id across talent changes).
 *
 * Bars: each set keeps its own 144 action buttons. Before a load, and at logout, the set the active spec was last
 * loaded from (or saved to) is synced with the current buttons, glyphs, and pet, but only while the talents still
 * match that set exactly, so a layout change is never lost and a set is never overwritten by different talents.
 *
 * Pet talents: hunter pets come back with their talents reset by the core when the owner loses Beast Mastery's extra
 * pet points (Pet::InitTalentForLevel). After a load, the first time each pet the set has talents for is called (before
 * logout), the pet is given those talents and its saved action bar a moment later; later summons leave the pet's
 * talents alone, so changes the player makes are kept (and saved into the set at the next save or load while the pet
 * is out).
 *
 * Other characters' builds (Chris, 2026-12-29): every saved set of every player character, and the talents every level 80
 * uses right now, can be read and loaded by characters of the same class. Nothing is stored for that: the lists are read
 * from the sets and from character_talent. A build of another character is its talents alone; the glyphs, bars, and pet of
 * the one that loads it stay. Its name is kept in tofu_talent_equipped with the talents it gave, and shows as equipped for
 * as long as the talents are still those. Bot accounts are left out. A reset is a load of a build with no talents.
 *
 * Equal builds (Chris, 2026-12-31): the server's list shows builds with the same talents and ranks once, under the name of
 * the one that was there first, with the other names beside it. A set counts from when it was saved with those talents; what
 * a level 80 uses without saving it, from when it was first seen (tofu_talent_seen: at a logout, when a list is opened, and
 * when a set is saved). A build can only be taken from the list, so its first owner is always seen before the copies.
 */

#include "tofu_talent_sets.h"

#include "CharmInfo.h"
#include "Chat.h"
#include "Config.h"
#include "DBCStores.h"
#include "DatabaseEnv.h"
#include "GameTime.h"
#include "GossipDef.h"
#include "Group.h"
#include "GroupReference.h"
#include "Log.h"
#include "ObjectAccessor.h"
#include "ObjectMgr.h"
#include "Pet.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "SpellAuraEffects.h"
#include "SpellAuras.h"
#include "SpellHistory.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "StringConvert.h"
#include "Tokenize.h"
#include "World.h"
#include "WorldSession.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace
{
    // Player settings: the same source as the main file (index 0 is its refund amount). Index 1 + spec holds the id of
    // the set that spec was last loaded from or saved to (0 = none).
    constexpr char SETTING_SOURCE[] = "mod-tofu-character-services";
    constexpr uint32 SETTING_ACTIVE_SET = 1;

    // mod-challenge-modes keeps its challenges as player settings; index 7 is Iron Man (no talents).
    constexpr char CHALLENGE_SETTING_SOURCE[] = "mod-challenge-modes";
    constexpr uint32 CHALLENGE_IRON_MAN = 7;

    constexpr std::size_t NAME_MAX_LENGTH = 24;

    // What a class trainer casts for a Dual Talent Specialization.
    constexpr uint32 SPELL_TEACH_DUAL_SPEC = 63680;
    constexpr uint32 SPELL_LEARN_DUAL_SPEC = 63624;

    // Characters of this level list their current talents without saving them.
    constexpr uint8 LISTED_LEVEL = 80;

    struct Config
    {
        bool enable = false;
        uint32 loadCost = 0;
        uint32 resetCost = 0;
        std::string botPrefix;          // accounts whose characters are never listed
        bool includeGlyphs = true;
        bool includeBars = true;
        bool clearOwnBuffs = true;
        std::vector<uint32> cooldownOnLoad;
    };

    Config g_Config;

    // Hunter pets that get their saved talents at their next summon: character GUID counter -> pet numbers. Filled by
    // a load, emptied as each pet is called (and at logout), so talents the player changes later are never reverted.
    // Pet events run on map threads, so access is locked.
    std::mutex g_PendingPetsMutex;
    std::unordered_map<uint32, std::unordered_set<uint32>> g_PendingPets;

    // talent id -> rank index (0 = rank 1), as Talent.dbc and Player::LearnTalent count them.
    using TalentMap = std::map<uint32, uint8>;

    struct BarButton
    {
        uint8 button = 0;
        uint32 action = 0;
        uint8 type = 0;
    };

    struct PetData
    {
        uint32 petNumber = 0;
        TalentMap talents;
        std::array<uint32, MAX_UNIT_ACTION_BAR_INDEX> bar{};
    };

    struct SetSummary
    {
        uint32 id = 0;
        std::string name;
        std::array<uint32, 3> points{};
    };

    struct SetData
    {
        uint32 id = 0;
        std::string name;
        uint8 classId = 0;
        std::array<uint32, MAX_GLYPH_SLOT_INDEX> glyphs{};
        TalentMap talents;
        std::vector<BarButton> bars;
    };

    void Notify(Player* player, std::string const& text)
    {
        ChatHandler handler(player->GetSession());
        handler.SendNotification(text);
        handler.SendSysMessage(text);
    }

    std::string MoneyText(uint32 copper)
    {
        uint32 gold = copper / 10000;
        uint32 silver = (copper % 10000) / 100;
        uint32 rest = copper % 100;
        std::string text;
        if (gold)
            text += std::to_string(gold) + "g ";
        if (silver)
            text += std::to_string(silver) + "s ";
        if (rest || text.empty())
            text += std::to_string(rest) + "c ";
        text.pop_back();
        return text;
    }

    std::string Trim(std::string text)
    {
        auto notSpace = [](unsigned char c) { return !std::isspace(c); };
        text.erase(text.begin(), std::find_if(text.begin(), text.end(), notSpace));
        text.erase(std::find_if(text.rbegin(), text.rend(), notSpace).base(), text.end());
        return text;
    }

    // Letters, digits, spaces, and - _ ( ) / + . , only: no quotes (names go into SQL text) and no | (chat escapes).
    bool IsValidSetName(std::string const& name)
    {
        if (name.empty() || name.size() > NAME_MAX_LENGTH)
            return false;
        for (unsigned char c : name)
            if (!std::isalnum(c) && c != ' ' && c != '-' && c != '_' && c != '(' && c != ')' && c != '/' && c != '+' && c != '.' && c != ',')
                return false;
        return true;
    }

    bool IsBot(Player* player)
    {
        return !player->GetSession() || player->GetSession()->IsHeadless();
    }

    // ---------- capture ----------

    TalentMap CaptureTalents(Player* player)
    {
        TalentMap talents;
        uint8 const spec = player->GetActiveSpec();
        for (auto const& [spellId, talent] : player->GetTalentMap())
        {
            if (!talent || talent->State == PLAYERSPELL_REMOVED || !talent->IsInSpec(spec))
                continue;
            TalentSpellPos const* pos = GetTalentSpellPos(spellId);
            if (!pos)
                continue;
            auto itr = talents.find(pos->talent_id);
            if (itr == talents.end() || itr->second < pos->rank)
                talents[pos->talent_id] = pos->rank;
        }
        return talents;
    }

    std::array<uint32, MAX_GLYPH_SLOT_INDEX> CaptureGlyphs(Player* player)
    {
        std::array<uint32, MAX_GLYPH_SLOT_INDEX> glyphs{};
        for (uint8 slot = 0; slot < MAX_GLYPH_SLOT_INDEX; ++slot)
            glyphs[slot] = player->GetGlyph(slot);
        return glyphs;
    }

    std::vector<BarButton> CaptureBars(Player* player)
    {
        std::vector<BarButton> bars;
        for (uint8 button = 0; button < MAX_ACTION_BUTTONS; ++button)
            if (ActionButton const* ab = player->GetActionButton(button))
                bars.push_back({ button, ab->GetAction(), uint8(ab->GetType()) });
        return bars;
    }

    TalentMap CapturePetTalents(Pet* pet)
    {
        TalentMap talents;
        for (auto const& [spellId, petSpell] : pet->m_spells)
        {
            if (petSpell.state == PETSPELL_REMOVED)
                continue;
            TalentSpellPos const* pos = GetTalentSpellPos(spellId);
            if (!pos)
                continue;
            auto itr = talents.find(pos->talent_id);
            if (itr == talents.end() || itr->second < pos->rank)
                talents[pos->talent_id] = pos->rank;
        }
        return talents;
    }

    // Only hunter pets have talents.
    std::optional<PetData> CapturePet(Player* player)
    {
        Pet* pet = player->GetPet();
        if (!pet || !pet->IsInWorld() || pet->getPetType() != HUNTER_PET || !pet->GetCharmInfo())
            return std::nullopt;

        PetData data;
        data.petNumber = pet->GetCharmInfo()->GetPetNumber();
        data.talents = CapturePetTalents(pet);
        for (uint8 i = 0; i < MAX_UNIT_ACTION_BAR_INDEX; ++i)
            data.bar[i] = pet->GetCharmInfo()->GetActionBarEntry(i)->packedData;
        return data;
    }

    // ---------- storage (acore_characters, tables from data/sql/db-characters) ----------

    std::vector<SetSummary> LoadSummaries(uint32 guid)
    {
        std::vector<SetSummary> sets;
        std::map<uint32, std::size_t> index;
        if (QueryResult result = CharacterDatabase.Query("SELECT set_id, name FROM tofu_talent_set WHERE guid = {} ORDER BY set_id", guid))
        {
            do
            {
                Field* fields = result->Fetch();
                SetSummary summary;
                summary.id = fields[0].Get<uint32>();
                summary.name = fields[1].Get<std::string>();
                index[summary.id] = sets.size();
                sets.push_back(summary);
            } while (result->NextRow());
        }

        if (QueryResult result = CharacterDatabase.Query("SELECT set_id, talent_id, talent_rank FROM tofu_talent_set_talent WHERE guid = {}", guid))
        {
            do
            {
                Field* fields = result->Fetch();
                auto itr = index.find(fields[0].Get<uint32>());
                if (itr == index.end())
                    continue;
                TalentEntry const* talent = sTalentStore.LookupEntry(fields[1].Get<uint32>());
                if (!talent)
                    continue;
                TalentTabEntry const* tab = sTalentTabStore.LookupEntry(talent->TalentTab);
                if (!tab || tab->tabpage > 2)
                    continue;
                sets[itr->second].points[tab->tabpage] += fields[2].Get<uint32>() + 1;
            } while (result->NextRow());
        }
        return sets;
    }

    std::optional<SetData> LoadSet(uint32 guid, uint32 id, bool withBars)
    {
        QueryResult result = CharacterDatabase.Query("SELECT name, class, glyph1, glyph2, glyph3, glyph4, glyph5, glyph6 FROM tofu_talent_set WHERE guid = {} AND set_id = {}", guid, id);
        if (!result)
            return std::nullopt;

        SetData set;
        set.id = id;
        Field* fields = result->Fetch();
        set.name = fields[0].Get<std::string>();
        set.classId = fields[1].Get<uint8>();
        for (uint8 slot = 0; slot < MAX_GLYPH_SLOT_INDEX; ++slot)
            set.glyphs[slot] = fields[2 + slot].Get<uint32>();

        if (QueryResult talents = CharacterDatabase.Query("SELECT talent_id, talent_rank FROM tofu_talent_set_talent WHERE guid = {} AND set_id = {}", guid, id))
        {
            do
            {
                Field* row = talents->Fetch();
                set.talents[row[0].Get<uint32>()] = row[1].Get<uint8>();
            } while (talents->NextRow());
        }

        if (withBars)
        {
            if (QueryResult bars = CharacterDatabase.Query("SELECT button, action, type FROM tofu_talent_set_action WHERE guid = {} AND set_id = {} ORDER BY button", guid, id))
            {
                do
                {
                    Field* row = bars->Fetch();
                    set.bars.push_back({ row[0].Get<uint8>(), row[1].Get<uint32>(), row[2].Get<uint8>() });
                } while (bars->NextRow());
            }
        }
        return set;
    }

    // ---------- every character's builds ----------

    // One build in a list, or the one picked: setId 0 is what the character uses right now.
    struct BuildData
    {
        uint32 ownerGuid = 0;
        uint32 setId = 0;
        std::string name;               // for setId 0 the name it was taken under from another character, else the usual one
        std::string ownerName;
        uint32 ownerAccount = 0;
        uint8 ownerLevel = 0;
        uint8 spec = 0;                 // for setId 0: the spec in use
        uint32 since = 0;               // when the owner had these talents first; for setId 0 filled by SeeCurrent
        bool taken = false;             // for setId 0: loaded from another character's build
        TalentMap talents;
    };

    std::array<uint32, 3> PointsByTree(TalentMap const& talents)
    {
        std::array<uint32, 3> points{};
        for (auto const& [talentId, rank] : talents)
            if (TalentEntry const* talent = sTalentStore.LookupEntry(talentId))
                if (TalentTabEntry const* tab = sTalentTabStore.LookupEntry(talent->TalentTab))
                    if (tab->tabpage < points.size())
                        points[tab->tabpage] += rank + 1;
        return points;
    }

    // The name a build has when nobody gave it one: "Tofu 18/0/53".
    std::string DefaultName(std::string const& owner, TalentMap const& talents)
    {
        std::array<uint32, 3> const points = PointsByTree(talents);
        return owner + " " + std::to_string(points[0]) + "/" + std::to_string(points[1]) + "/" + std::to_string(points[2]);
    }

    // The part of a query's WHERE that every list shares: characters of a class that players own, optionally of one account or one character.
    std::string OwnerFilter(uint8 classId, uint32 account, uint32 ownerGuid)
    {
        std::string filter = "c.class = " + std::to_string(classId) + " AND c.account <> 0 AND c.deleteInfos_Name IS NULL";
        if (account)
            filter += " AND c.account = " + std::to_string(account);
        if (ownerGuid)
            filter += " AND c.guid = " + std::to_string(ownerGuid);
        if (!g_Config.botPrefix.empty())
        {
            std::string prefix = g_Config.botPrefix;
            CharacterDatabase.EscapeString(prefix);
            filter += " AND NOT EXISTS (SELECT 1 FROM `" + LoginDatabase.GetConnectionInfo()->database + "`.account a WHERE a.id = c.account AND LEFT(a.username, " + std::to_string(g_Config.botPrefix.size()) + ") = '" + prefix + "')";
        }
        return filter;
    }

    // The saved sets, in the order of their owners' names.
    std::vector<BuildData> SavedBuilds(std::string const& filter)
    {
        std::vector<BuildData> builds;
        QueryResult result = CharacterDatabase.Query("SELECT s.guid, s.set_id, s.name, c.name, c.account, c.level, t.talent_id, t.talent_rank, s.saved_at FROM tofu_talent_set s JOIN characters c ON c.guid = s.guid "
            "LEFT JOIN tofu_talent_set_talent t ON t.guid = s.guid AND t.set_id = s.set_id WHERE s.class = c.class AND {} ORDER BY c.name, s.guid, s.set_id", filter);
        if (!result)
            return builds;
        do
        {
            Field* fields = result->Fetch();
            uint32 const guid = fields[0].Get<uint32>();
            uint32 const setId = fields[1].Get<uint32>();
            if (builds.empty() || builds.back().ownerGuid != guid || builds.back().setId != setId)
            {
                BuildData build;
                build.ownerGuid = guid;
                build.setId = setId;
                build.name = fields[2].Get<std::string>();
                build.ownerName = fields[3].Get<std::string>();
                build.ownerAccount = fields[4].Get<uint32>();
                build.ownerLevel = fields[5].Get<uint8>();
                build.since = fields[8].Get<uint32>();
                builds.push_back(std::move(build));
            }
            if (!fields[6].IsNull())
                builds.back().talents[fields[6].Get<uint32>()] = fields[7].Get<uint8>();
        } while (result->NextRow());
        return builds;
    }

    // The talents as text, to compare with later: "12:4,40:0".
    std::string TalentText(TalentMap const& talents)
    {
        std::string text;
        for (auto const& [talentId, rank] : talents)
            text += (text.empty() ? "" : ",") + std::to_string(talentId) + ":" + std::to_string(uint32(rank));
        return text;
    }

    // The rows of tofu_talent_equipped or tofu_talent_seen for the characters of a list: (guid, spec) -> value, talents.
    template <typename T>
    std::map<std::pair<uint32, uint8>, std::pair<T, std::string>> SpecRows(char const* table, char const* column, std::string const& filter)
    {
        std::map<std::pair<uint32, uint8>, std::pair<T, std::string>> rows;
        if (QueryResult result = CharacterDatabase.Query("SELECT x.guid, x.spec, x.{}, x.talents FROM {} x JOIN characters c ON c.guid = x.guid WHERE {}", column, table, filter))
        {
            do
            {
                Field* fields = result->Fetch();
                rows[{ fields[0].Get<uint32>(), fields[1].Get<uint8>() }] = { fields[2].Get<T>(), fields[3].Get<std::string>() };
            } while (result->NextRow());
        }
        return rows;
    }

    // What every character of LISTED_LEVEL uses right now: from the character itself while it is in the world, because the database is behind it, else as it was last saved.
    std::vector<BuildData> CurrentBuilds(std::string const& filter)
    {
        std::vector<BuildData> builds;
        QueryResult result = CharacterDatabase.Query("SELECT c.guid, c.name, c.account, c.level, t.spell, c.activeTalentGroup FROM characters c LEFT JOIN character_talent t ON t.guid = c.guid AND (t.specMask & (1 << c.activeTalentGroup)) <> 0 "
            "WHERE c.level >= {} AND {} ORDER BY c.name, c.guid", uint32(LISTED_LEVEL), filter);
        if (!result)
            return builds;
        do
        {
            Field* fields = result->Fetch();
            uint32 const guid = fields[0].Get<uint32>();
            if (builds.empty() || builds.back().ownerGuid != guid)
            {
                BuildData build;
                build.ownerGuid = guid;
                build.ownerName = fields[1].Get<std::string>();
                build.ownerAccount = fields[2].Get<uint32>();
                build.ownerLevel = fields[3].Get<uint8>();
                build.spec = fields[5].Get<uint8>();
                builds.push_back(std::move(build));
            }
            if (fields[4].IsNull())
                continue;
            if (TalentSpellPos const* pos = GetTalentSpellPos(fields[4].Get<uint32>()))
            {
                auto [itr, isNew] = builds.back().talents.try_emplace(pos->talent_id, pos->rank);
                if (!isNew)
                    itr->second = std::max(itr->second, pos->rank);
            }
        } while (result->NextRow());

        for (BuildData& build : builds)
            if (Player* owner = ObjectAccessor::FindPlayerByLowGUID(build.ownerGuid))
            {
                build.talents = CaptureTalents(owner);
                build.spec = owner->GetActiveSpec();
            }
        std::erase_if(builds, [](BuildData const& build) { return build.talents.empty(); });

        auto const equipped = SpecRows<std::string>("tofu_talent_equipped", "name", filter);
        for (BuildData& build : builds)
        {
            auto itr = equipped.find({ build.ownerGuid, build.spec });
            build.taken = itr != equipped.end() && itr->second.second == TalentText(build.talents);
            build.name = build.taken ? itr->second.first : DefaultName(build.ownerName, build.talents);
        }
        return builds;
    }

    // Fills in since when each of the current builds is in use, and writes down those not seen before.
    void SeeCurrent(std::vector<BuildData>& builds, std::string const& filter)
    {
        auto const seen = SpecRows<uint32>("tofu_talent_seen", "since", filter);
        uint32 const now = uint32(GameTime::GetGameTime().count());
        CharacterDatabaseTransaction trans = CharacterDatabase.BeginTransaction();
        bool any = false;
        for (BuildData& build : builds)
        {
            std::string const text = TalentText(build.talents);
            auto itr = seen.find({ build.ownerGuid, build.spec });
            if (itr != seen.end() && itr->second.second == text)
            {
                build.since = itr->second.first;
                continue;
            }
            build.since = now;
            trans->Append("REPLACE INTO tofu_talent_seen (guid, spec, since, talents) VALUES ({}, {}, {}, '{}')", build.ownerGuid, uint32(build.spec), now, text);
            any = true;
        }
        if (any)
            CharacterDatabase.DirectCommitTransaction(trans);
    }

    // The same for one character in the world: since when it has its talents, now for one below LISTED_LEVEL.
    uint32 SeeCurrent(Player* player)
    {
        BuildData build;
        build.ownerGuid = player->GetGUID().GetCounter();
        build.spec = player->GetActiveSpec();
        build.talents = CaptureTalents(player);
        if (player->GetLevel() < LISTED_LEVEL || build.talents.empty())
            return uint32(GameTime::GetGameTime().count());
        std::vector<BuildData> one{ std::move(build) };
        SeeCurrent(one, "c.guid = " + std::to_string(player->GetGUID().GetCounter()));
        return one.front().since;
    }

    // One build that this player may read; nothing for another class, a bot, or a deleted character.
    std::optional<BuildData> FindBuild(Player* player, uint32 ownerGuid, uint32 setId)
    {
        if (!ownerGuid)
            return std::nullopt;
        std::string const filter = OwnerFilter(player->getClass(), 0, ownerGuid);
        for (BuildData& build : setId ? SavedBuilds(filter) : CurrentBuilds(filter))
            if (build.setId == setId)
                return std::move(build);
        return std::nullopt;
    }

    void ForgetEquipped(Player* player)
    {
        CharacterDatabase.DirectExecute("DELETE FROM tofu_talent_equipped WHERE guid = {} AND spec = {}", player->GetGUID().GetCounter(), uint32(player->GetActiveSpec()));
    }

    // The name of a build the active spec now has from another character, with the talents it gave.
    void RememberEquipped(Player* player, std::string name)
    {
        CharacterDatabase.EscapeString(name);
        CharacterDatabase.DirectExecute("REPLACE INTO tofu_talent_equipped (guid, spec, name, talents) VALUES ({}, {}, '{}', '{}')", player->GetGUID().GetCounter(), uint32(player->GetActiveSpec()), name, TalentText(CaptureTalents(player)));
    }

    std::optional<PetData> LoadPet(uint32 guid, uint32 id, uint32 petNumber)
    {
        PetData data;
        data.petNumber = petNumber;
        bool found = false;

        if (QueryResult talents = CharacterDatabase.Query("SELECT talent_id, talent_rank FROM tofu_talent_set_pet_talent WHERE guid = {} AND set_id = {} AND pet_number = {}", guid, id, petNumber))
        {
            found = true;
            do
            {
                Field* row = talents->Fetch();
                data.talents[row[0].Get<uint32>()] = row[1].Get<uint8>();
            } while (talents->NextRow());
        }

        if (QueryResult bar = CharacterDatabase.Query("SELECT slot, packed FROM tofu_talent_set_pet_bar WHERE guid = {} AND set_id = {} AND pet_number = {}", guid, id, petNumber))
        {
            found = true;
            do
            {
                Field* row = bar->Fetch();
                uint8 slot = row[0].Get<uint8>();
                if (slot < MAX_UNIT_ACTION_BAR_INDEX)
                    data.bar[slot] = row[1].Get<uint32>();
            } while (bar->NextRow());
        }

        if (!found)
            return std::nullopt;
        return data;
    }

    void AppendPet(CharacterDatabaseTransaction trans, uint32 guid, uint32 id, PetData const& pet)
    {
        trans->Append("DELETE FROM tofu_talent_set_pet_talent WHERE guid = {} AND set_id = {} AND pet_number = {}", guid, id, pet.petNumber);
        trans->Append("DELETE FROM tofu_talent_set_pet_bar WHERE guid = {} AND set_id = {} AND pet_number = {}", guid, id, pet.petNumber);
        for (auto const& [talentId, rank] : pet.talents)
            trans->Append("INSERT INTO tofu_talent_set_pet_talent (guid, set_id, pet_number, talent_id, talent_rank) VALUES ({}, {}, {}, {}, {})", guid, id, pet.petNumber, talentId, uint32(rank));
        for (uint8 slot = 0; slot < MAX_UNIT_ACTION_BAR_INDEX; ++slot)
            trans->Append("INSERT INTO tofu_talent_set_pet_bar (guid, set_id, pet_number, slot, packed) VALUES ({}, {}, {}, {}, {})", guid, id, pet.petNumber, uint32(slot), pet.bar[slot]);
    }

    void AppendBars(CharacterDatabaseTransaction trans, uint32 guid, uint32 id, std::vector<BarButton> const& bars)
    {
        trans->Append("DELETE FROM tofu_talent_set_action WHERE guid = {} AND set_id = {}", guid, id);
        for (BarButton const& b : bars)
            trans->Append("INSERT INTO tofu_talent_set_action (guid, set_id, button, action, type) VALUES ({}, {}, {}, {}, {})", guid, id, uint32(b.button), b.action, uint32(b.type));
    }

    void AppendGlyphs(CharacterDatabaseTransaction trans, uint32 guid, uint32 id, std::array<uint32, MAX_GLYPH_SLOT_INDEX> const& g)
    {
        trans->Append("UPDATE tofu_talent_set SET glyph1 = {}, glyph2 = {}, glyph3 = {}, glyph4 = {}, glyph5 = {}, glyph6 = {} WHERE guid = {} AND set_id = {}", g[0], g[1], g[2], g[3], g[4], g[5], guid, id);
    }

    // Writes the player's current active spec into set id (new or overwritten). The name is validated by the caller.
    // other: these talents in place of the player's own; the set is then not the one in use.
    void WriteSet(Player* player, uint32 id, std::string name, TalentMap const* other = nullptr)
    {
        uint32 const guid = player->GetGUID().GetCounter();
        TalentMap const talents = other ? *other : CaptureTalents(player);
        CharacterDatabase.EscapeString(name);

        // Talents that were there before keep their time: those of the set that is overwritten, and those in use for a while.
        uint32 since = other ? uint32(GameTime::GetGameTime().count()) : SeeCurrent(player);
        if (std::optional<SetData> old = LoadSet(guid, id, false); old && old->talents == talents)
            if (QueryResult result = CharacterDatabase.Query("SELECT saved_at FROM tofu_talent_set WHERE guid = {} AND set_id = {}", guid, id))
                since = std::min(since, (*result)[0].Get<uint32>());

        CharacterDatabaseTransaction trans = CharacterDatabase.BeginTransaction();
        trans->Append("DELETE FROM tofu_talent_set WHERE guid = {} AND set_id = {}", guid, id);
        trans->Append("DELETE FROM tofu_talent_set_talent WHERE guid = {} AND set_id = {}", guid, id);
        trans->Append("DELETE FROM tofu_talent_set_pet_talent WHERE guid = {} AND set_id = {}", guid, id);
        trans->Append("DELETE FROM tofu_talent_set_pet_bar WHERE guid = {} AND set_id = {}", guid, id);
        trans->Append("INSERT INTO tofu_talent_set (guid, set_id, name, class, saved_at) VALUES ({}, {}, '{}', {}, {})", guid, id, name, uint32(player->getClass()), since);
        for (auto const& [talentId, rank] : talents)
            trans->Append("INSERT INTO tofu_talent_set_talent (guid, set_id, talent_id, talent_rank) VALUES ({}, {}, {}, {})", guid, id, talentId, uint32(rank));
        AppendGlyphs(trans, guid, id, CaptureGlyphs(player));
        AppendBars(trans, guid, id, CaptureBars(player));
        if (std::optional<PetData> pet = CapturePet(player))
            AppendPet(trans, guid, id, *pet);
        CharacterDatabase.DirectCommitTransaction(trans);

        if (other)
            return;
        player->UpdatePlayerSetting(SETTING_SOURCE, SETTING_ACTIVE_SET + player->GetActiveSpec(), id);
        ForgetEquipped(player);
    }

    void DeleteSet(uint32 guid, uint32 id)
    {
        CharacterDatabaseTransaction trans = CharacterDatabase.BeginTransaction();
        trans->Append("DELETE FROM tofu_talent_set WHERE guid = {} AND set_id = {}", guid, id);
        trans->Append("DELETE FROM tofu_talent_set_talent WHERE guid = {} AND set_id = {}", guid, id);
        trans->Append("DELETE FROM tofu_talent_set_action WHERE guid = {} AND set_id = {}", guid, id);
        trans->Append("DELETE FROM tofu_talent_set_pet_talent WHERE guid = {} AND set_id = {}", guid, id);
        trans->Append("DELETE FROM tofu_talent_set_pet_bar WHERE guid = {} AND set_id = {}", guid, id);
        CharacterDatabase.DirectCommitTransaction(trans);
    }

    uint32 ActiveSetId(Player* player)
    {
        return player->GetPlayerSetting(SETTING_SOURCE, SETTING_ACTIVE_SET + player->GetActiveSpec()).value;
    }

    // Keeps the active spec's set current: bars, glyphs, and the pet that is out, only while the talents still match it.
    void SyncActiveSet(Player* player)
    {
        uint32 const id = ActiveSetId(player);
        if (!id)
            return;
        uint32 const guid = player->GetGUID().GetCounter();
        std::optional<SetData> set = LoadSet(guid, id, false);
        if (!set || set->classId != player->getClass() || set->talents != CaptureTalents(player))
            return;

        CharacterDatabaseTransaction trans = CharacterDatabase.BeginTransaction();
        AppendGlyphs(trans, guid, id, CaptureGlyphs(player));
        AppendBars(trans, guid, id, CaptureBars(player));
        if (std::optional<PetData> pet = CapturePet(player))
            AppendPet(trans, guid, id, *pet);
        CharacterDatabase.DirectCommitTransaction(trans);
    }

    // ---------- applying ----------

    std::vector<std::pair<uint32, uint8>> SortedForLearning(TalentMap const& talents)
    {
        std::vector<std::pair<uint32, uint8>> order(talents.begin(), talents.end());
        std::sort(order.begin(), order.end(), [](auto const& a, auto const& b)
        {
            TalentEntry const* ta = sTalentStore.LookupEntry(a.first);
            TalentEntry const* tb = sTalentStore.LookupEntry(b.first);
            uint32 const rowA = ta ? ta->Row : 0;
            uint32 const rowB = tb ? tb->Row : 0;
            if (rowA != rowB)
                return rowA < rowB;
            uint32 const colA = ta ? ta->Col : 0;
            uint32 const colB = tb ? tb->Col : 0;
            if (colA != colB)
                return colA < colB;
            return a.first < b.first;
        });
        return order;
    }

    uint32 PointsIn(TalentMap const& talents)
    {
        uint32 points = 0;
        for (auto const& entry : talents)
            points += entry.second + 1;
        return points;
    }

    // Gives the pet the saved talents (through the normal pet talent rules) and its saved action bar.
    void ApplyPet(Player* player, Pet* pet, PetData const& data)
    {
        if (CapturePetTalents(pet) != data.talents)
        {
            pet->resetTalents();
            // Repeated passes, because a talent can depend on one later in the order (an arrow within a row).
            auto const order = SortedForLearning(data.talents);
            for (uint32 pass = 0; pass < MAX_TALENT_RANK + 1; ++pass)
            {
                TalentMap const before = CapturePetTalents(pet);
                for (auto const& [talentId, rank] : order)
                {
                    auto itr = before.find(talentId);
                    if (itr == before.end() || itr->second < rank)
                        player->LearnPetTalent(pet->GetGUID(), talentId, rank);
                }
                if (CapturePetTalents(pet) == before)
                    break;
            }
        }

        CharmInfo* charmInfo = pet->GetCharmInfo();
        if (!charmInfo)
            return;
        for (uint8 slot = 0; slot < MAX_UNIT_ACTION_BAR_INDEX; ++slot)
        {
            uint32 const packed = data.bar[slot];
            uint32 const action = UNIT_ACTION_BUTTON_ACTION(packed);
            ActiveStates const type = ActiveStates(UNIT_ACTION_BUTTON_TYPE(packed));
            bool const isSpell = type == ACT_PASSIVE || type == ACT_DISABLED || type == ACT_ENABLED;
            if (isSpell && action && !pet->HasSpell(action))
                continue;
            charmInfo->SetActionBar(slot, action, type);
            if (isSpell && action && type != ACT_PASSIVE)
                if (SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(action))
                    pet->ToggleAutocast(spellInfo, type == ACT_ENABLED);
        }
        player->PetSpellInitialize();
        player->SendTalentsInfoData(true);
    }

    // Every spell, talent, and glyph spell the player has in the active spec.
    std::unordered_set<uint32> KnownSpecSpells(Player* player)
    {
        std::unordered_set<uint32> known;
        uint8 const spec = player->GetActiveSpec();
        for (auto const& [spellId, spell] : player->GetSpellMap())
            if (spell && spell->State != PLAYERSPELL_REMOVED && spell->Active && spell->IsInSpec(spec))
                known.insert(spellId);
        for (auto const& [spellId, talent] : player->GetTalentMap())
            if (talent && talent->State != PLAYERSPELL_REMOVED && talent->IsInSpec(spec))
                known.insert(spellId);
        for (uint8 slot = 0; slot < MAX_GLYPH_SLOT_INDEX; ++slot)
            if (GlyphPropertiesEntry const* glyph = sGlyphPropertiesStore.LookupEntry(player->GetGlyph(slot)))
                known.insert(glyph->SpellId);
        return known;
    }

    // Spells the player keeps on all the time: presences, aspects, paladin auras, tracking, forms, and other lasting auras
    // that cover the group (Trueshot Aura). Not the lasting buffs with a cooldown of their own (Combustion, Presence of Mind).
    bool IsStanceLike(SpellInfo const* info)
    {
        if (info->IsPassive() || info->RecoveryTime)
            return false;
        switch (info->GetSpellSpecific())
        {
            case SPELL_SPECIFIC_PRESENCE:
            case SPELL_SPECIFIC_ASPECT:
            case SPELL_SPECIFIC_AURA:
            case SPELL_SPECIFIC_TRACKER:
                return true;
            default:
                return info->HasAreaAuraEffect() || info->HasAura(SPELL_AURA_MOD_SHAPESHIFT);
        }
    }

    // The stance-like spells the player has on itself from its own cast.
    std::vector<uint32> ActiveStances(Player* player)
    {
        std::vector<uint32> stances;
        for (auto const& [spellId, application] : player->GetAppliedAuras())
        {
            Aura const* aura = application ? application->GetBase() : nullptr;
            if (aura && !aura->IsRemoved() && aura->IsPermanent() && aura->GetCasterGUID() == player->GetGUID() && !aura->GetCastItemGUID() && player->HasActiveSpell(spellId) && IsStanceLike(aura->GetSpellInfo()))
                stances.push_back(spellId);
        }
        return stances;
    }

    // Casts again what the load took off and the new set still has. Their strength and their talent bonuses (Improved
    // Devotion Aura, Improved Blood Presence) are fixed when they are cast, so keeping the old aura would keep the old talents.
    void RestoreStances(Player* player, std::vector<uint32> const& stances)
    {
        for (uint32 spellId : stances)
            if (player->HasActiveSpell(spellId) && !player->HasAura(spellId, player->GetGUID()))
                player->CastSpell(player, spellId, true);
    }

    // Removes the auras the player cast that must not outlive the swap (see the file comment), from one unit.
    // Only positive auras: lockouts and markers the player cast (Forbearance, Weakened Soul, Hypothermia, Sated,
    // Exhaustion, the immunity markers) must stay, or a load would allow a second immunity or Bloodlust.
    void ClearAurasOn(Player* player, Unit* target, std::unordered_set<uint32> const& lost, std::unordered_set<uint32> const& ownChains, uint32 classFamily)
    {
        std::set<uint32> remove;
        for (auto const& [spellId, application] : target->GetAppliedAuras())
        {
            Aura const* aura = application ? application->GetBase() : nullptr;
            if (!aura || aura->IsRemoved() || !application->IsPositive() || aura->GetCasterGUID() != player->GetGUID() || aura->GetCastItemGUID())
                continue;

            if (lost.count(aura->GetId()))
            {
                remove.insert(aura->GetId());
                continue;
            }
            if (SpellInfo const* trigger = aura->GetTriggeredByAuraSpellInfo())
                if (lost.count(trigger->Id))
                {
                    remove.insert(aura->GetId());
                    continue;
                }

            if (!g_Config.clearOwnBuffs || aura->IsPassive())
                continue;
            SpellInfo const* info = aura->GetSpellInfo();
            if (!info || info->SpellFamilyName != classFamily || !ownChains.count(sSpellMgr->GetFirstSpellInChain(info->Id)))
                continue;
            // The player's own stances and forms stay (one the new set lacks was removed above).
            if (target == player && info->HasAura(SPELL_AURA_MOD_SHAPESHIFT))
                continue;
            remove.insert(aura->GetId());
        }

        for (uint32 spellId : remove)
            target->RemoveAurasDueToSpell(spellId, player->GetGUID());
    }

    // before: every spell, talent, and glyph spell the player had before the load (KnownSpecSpells).
    void ClearAuras(Player* player, std::unordered_set<uint32> const& lost, std::unordered_set<uint32> const& before)
    {
        uint32 classFamily = 0;
        if (ChrClassesEntry const* classEntry = sChrClassesStore.LookupEntry(player->getClass()))
            classFamily = classEntry->spellfamily;

        // The own-buff sweep covers only spells the player could cast itself (by the first rank of each chain).
        std::unordered_set<uint32> ownChains;
        for (uint32 spellId : before)
            ownChains.insert(sSpellMgr->GetFirstSpellInChain(spellId));

        ClearAurasOn(player, player, lost, ownChains, classFamily);

        Group* group = player->GetGroup();
        if (!group)
            return;
        for (GroupReference* ref = group->GetFirstMember(); ref; ref = ref->next())
        {
            Player* member = ref->GetSource();
            if (!member || member == player || !member->IsInWorld() || member->GetMap() != player->GetMap())
                continue;
            ClearAurasOn(player, member, lost, ownChains, classFamily);
            if (Pet* pet = member->GetPet())
                if (pet->IsInWorld())
                    ClearAurasOn(player, pet, lost, ownChains, classFamily);
        }
    }

    // As Player::ActivateSpec: remove the player's single-target auras on others that the new spec cannot cast.
    void ClearSingleCastAuras(Player* player)
    {
        Unit::AuraList& auras = player->GetSingleCastAuras();
        for (auto itr = auras.begin(); itr != auras.end();)
        {
            Aura* aura = *itr;
            if (!player->HasActiveSpell(aura->GetId()) && !player->HasTalent(aura->GetId(), player->GetActiveSpec()) && !aura->GetCastItemGUID())
            {
                aura->Remove();
                itr = auras.begin();
            }
            else
                ++itr;
        }
    }

    void StartLoadCooldowns(Player* player)
    {
        for (uint32 spellId : g_Config.cooldownOnLoad)
        {
            if (!player->HasActiveSpell(spellId))
                continue;
            SpellInfo const* info = sSpellMgr->GetSpellInfo(spellId);
            if (!info || player->GetSpellHistory()->HasCooldown(info))
                continue;
            player->GetSpellHistory()->StartCooldown(info, 0);
            if (uint32 remaining = player->GetSpellHistory()->GetRemainingCooldown(info))
            {
                WorldPacket data;
                player->BuildCooldownPacket(data, SPELL_COOLDOWN_FLAG_NONE, spellId, remaining);
                player->SendDirectMessage(&data);
            }
        }
    }

    // Why the player cannot load a set right now, or empty.
    std::string LoadRefusal(Player* player)
    {
        if (IsBot(player))
            return "Bots cannot use talent sets.";
        if (player->GetPlayerSetting(CHALLENGE_SETTING_SOURCE, CHALLENGE_IRON_MAN).value)
            return "Iron Man characters cannot use talent sets.";
        if (!player->IsAlive())
            return "You cannot change talents while dead.";
        if (player->IsInCombat())
            return "You cannot change talents in combat.";
        if (player->duel)
            return "You cannot change talents during a duel.";
        if (player->InBattleground() || player->InArena() || player->GetMap()->IsBattlegroundOrArena())
            return "You cannot change talents in a battleground or arena.";
        if (player->IsInFlight())
            return "You cannot change talents on a flight path.";
        if (player->GetVehicle())
            return "You cannot change talents in a vehicle.";
        if (player->IsMounted())
            return "Dismount first.";
        return "";
    }

    // What a load puts on the character.
    struct LoadPlan
    {
        SetData set;                    // id 0: not one of the character's own sets
        bool own = false;               // one of its own sets: glyphs, bars, and pets too
        bool reset = false;             // no talents: Reset Talents
        uint32 cost = 0;
    };

    void ApplyLoad(Player* player, LoadPlan const& plan)
    {
        SetData const* set = &plan.set;
        uint32 const guid = player->GetGUID().GetCounter();
        uint32 const id = plan.own ? set->id : 0;
        bool const withGlyphs = plan.own && g_Config.includeGlyphs;
        bool const withBars = plan.own && g_Config.includeBars;

        // The reset takes off an offhand that only Titan's Grip or a shaman's Dual Wield allowed (to the bags, or by mail
        // when they are full), and learning the talent again does not put it back; that is done below.
        ObjectGuid offhandGuid;
        if (Item* offhand = player->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_OFFHAND))
            offhandGuid = offhand->GetGUID();

        std::unordered_set<uint32> const before = KnownSpecSpells(player);
        std::vector<uint32> const stances = ActiveStances(player);

        // As Player::ActivateSpec: stop casting, send away the pet and everything summoned or controlled.
        if (player->IsNonMeleeSpellCast(false))
            player->InterruptNonMeleeSpells(false);
        if (Pet* pet = player->GetPet())
            player->RemovePet(pet, PET_SAVE_NOT_IN_SLOT);
        // A pet put away by a teleport would otherwise come back on its own; unslot it with no reagent refund.
        if (player->GetTemporaryUnsummonedPetNumber())
        {
            player->RemovePet(nullptr, PET_SAVE_NOT_IN_SLOT);
            player->SetTemporaryUnsummonedPetNumber(0);
        }
        player->ClearAllReactives();
        player->UnsummonAllTotems();
        player->RemoveAllControlled();

        if (withBars)
            player->SendActionButtons(2);   // the client clears its bars until the new ones arrive

        if (withGlyphs)
            for (uint8 slot = 0; slot < MAX_GLYPH_SLOT_INDEX; ++slot)
                if (GlyphPropertiesEntry const* glyph = sGlyphPropertiesStore.LookupEntry(player->GetGlyph(slot)))
                    player->RemoveAurasDueToSpell(glyph->SpellId);

        // Free reset of the active spec (no cost, no reset counter); it also handles Titan's Grip, Dual Wield, and the
        // offhand. With no talents spent it does nothing, which is fine.
        player->resetTalents(true);

        // Through the normal talent rules, lowest tier first, in repeated passes, because a talent can depend on one
        // later in the order (an arrow within a row). A pass that learns nothing ends it.
        auto const order = SortedForLearning(set->talents);
        std::set<uint32> learned;
        for (uint32 pass = 0; pass < MAX_TALENT_RANK + 1 && learned.size() < order.size(); ++pass)
        {
            std::size_t const learnedBefore = learned.size();
            for (auto const& [talentId, rank] : order)
            {
                if (learned.count(talentId))
                    continue;
                TalentEntry const* talent = sTalentStore.LookupEntry(talentId);
                if (!talent || rank >= MAX_TALENT_RANK || !talent->RankID[rank])
                {
                    learned.insert(talentId);   // not learnable at all; do not retry
                    continue;
                }
                player->LearnTalent(talentId, rank);
                if (player->HasTalent(talent->RankID[rank], player->GetActiveSpec()))
                    learned.insert(talentId);
            }
            if (learned.size() == learnedBefore)
                break;
        }
        TalentMap const nowTalents = CaptureTalents(player);
        uint32 learnedPoints = 0;
        for (auto const& [talentId, rank] : set->talents)
        {
            auto itr = nowTalents.find(talentId);
            if (itr != nowTalents.end())
                learnedPoints += std::min(itr->second, rank) + 1;
        }

        if (withGlyphs)
        {
            uint32 const enabledSlots = player->GetUInt32Value(PLAYER_GLYPHS_ENABLED);
            for (uint8 slot = 0; slot < MAX_GLYPH_SLOT_INDEX; ++slot)
            {
                uint32 glyphId = set->glyphs[slot];
                GlyphPropertiesEntry const* glyph = glyphId ? sGlyphPropertiesStore.LookupEntry(glyphId) : nullptr;
                GlyphSlotEntry const* glyphSlot = sGlyphSlotStore.LookupEntry(player->GetGlyphSlot(slot));
                if (!glyph || !(enabledSlots & (1 << slot)) || (glyphSlot && glyph->TypeFlags != glyphSlot->TypeFlags))
                    glyphId = 0;
                if (glyphId)
                    player->CastSpell(player, glyph->SpellId, TriggerCastFlags(TRIGGERED_FULL_MASK & ~(TRIGGERED_IGNORE_SHAPESHIFT | TRIGGERED_IGNORE_CASTER_AURASTATE)));
                player->SetGlyph(slot, glyphId, true);
            }
        }

        // Everything the player had before and does not have now.
        std::unordered_set<uint32> lost;
        std::unordered_set<uint32> const after = KnownSpecSpells(player);
        for (uint32 spellId : before)
            if (!after.count(spellId))
                lost.insert(spellId);

        ClearAuras(player, lost, before);
        ClearSingleCastAuras(player);

        // As Player::ActivateSpec: Righteous Fury goes, form bonuses are re-checked, and the offhand re-checked.
        if (player->getClass() == CLASS_PALADIN)
            player->RemoveAurasDueToSpell(25780);
        for (AuraEffect* aurEff : player->GetAuraEffectsByType(SPELL_AURA_MOD_SHAPESHIFT))
        {
            aurEff->HandleShapeshiftBoosts(player, false);
            aurEff->HandleShapeshiftBoosts(player, true);
        }
        player->AutoUnequipOffhandIfNeed();

        // The offhand the reset took off goes back on when the new set allows it.
        if (offhandGuid && !player->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_OFFHAND))
            if (Item* item = player->GetItemByGuid(offhandGuid))
                if (!item->IsEquipped())
                {
                    uint16 dest;
                    if (player->CanEquipItem(EQUIPMENT_SLOT_OFFHAND, dest, item, false) == EQUIP_ERR_OK)
                        player->SwapItem(item->GetPos(), dest);
                }

        RestoreStances(player, stances);

        // As a dual spec switch: mana and the current power start from 0.
        Powers const power = player->getPowerType();
        if (power != POWER_MANA)
            player->SetPower(POWER_MANA, 0);
        player->SetPower(power, 0);

        uint32 skipped = 0;
        if (withBars)
        {
            for (uint8 button = 0; button < MAX_ACTION_BUTTONS; ++button)
                player->removeActionButton(button);
            for (BarButton const& b : set->bars)
            {
                uint32 action = b.action;
                // A rank the character has since replaced: use the highest rank it has now.
                if (b.type == ACTION_BUTTON_SPELL && !player->HasActiveSpell(action))
                    for (uint32 rank = sSpellMgr->GetFirstSpellInChain(action); rank; rank = sSpellMgr->GetNextSpellInChain(rank))
                        if (player->HasActiveSpell(rank))
                            action = rank;
                if (!player->addActionButton(b.button, action, b.type))
                    ++skipped;
            }
        }
        player->SendActionButtons(1);

        StartLoadCooldowns(player);

        player->SendTalentsInfoData(false);
        player->UpdatePlayerSetting(SETTING_SOURCE, SETTING_ACTIVE_SET + player->GetActiveSpec(), id);
        if (plan.own || plan.reset)
            ForgetEquipped(player);
        else
            RememberEquipped(player, set->name);

        if (plan.cost)
            player->ModifyMoney(-int32(plan.cost));

        // Each pet the set has talents for gets them at its next summon.
        {
            std::unordered_set<uint32> pets;
            if (QueryResult result = !id ? nullptr : CharacterDatabase.Query("SELECT DISTINCT pet_number FROM tofu_talent_set_pet_talent WHERE guid = {} AND set_id = {}", guid, id))
            {
                do
                    pets.insert(result->Fetch()[0].Get<uint32>());
                while (result->NextRow());
            }
            std::lock_guard<std::mutex> lock(g_PendingPetsMutex);
            if (pets.empty())
                g_PendingPets.erase(guid);
            else
                g_PendingPets[guid] = std::move(pets);
        }

        player->SaveToDB(false, false);

        std::string const mailed = offhandGuid && !player->GetItemByGuid(offhandGuid) ? " Your bags were full, so your offhand is in your mailbox." : "";
        if (plan.reset)
        {
            LOG_INFO("module", "mod-tofu-character-services: {} (guid {}) reset the talents of spec {} for {} copper.", player->GetName(), guid, uint32(player->GetActiveSpec()) + 1, plan.cost);
            Notify(player, "Your talents are unlearned." + mailed);
            return;
        }

        uint32 const wanted = PointsIn(set->talents);
        LOG_INFO("module", "mod-tofu-character-services: {} (guid {}) loaded talent set {} '{}' into spec {}: {} of {} points, {} buttons skipped, {} copper.", player->GetName(), guid, id, set->name, uint32(player->GetActiveSpec()) + 1, learnedPoints, wanted, skipped, plan.cost);

        std::string text = "Loaded " + set->name + ": " + std::to_string(learnedPoints) + " of " + std::to_string(wanted) + " points";
        if (learnedPoints < wanted)
            text += " (not enough talent points for the rest)";
        if (skipped)
            text += "; " + std::to_string(skipped) + " action buttons skipped (spells you do not know)";
        Notify(player, text + "." + mailed);
    }

    // The checks that a load and a reset share; tells the player what is wrong. what: "Loading a talent set costs ".
    bool MayChange(Player* player, uint32 cost, std::string const& what)
    {
        std::string const refusal = LoadRefusal(player);
        if (!refusal.empty())
        {
            Notify(player, refusal);
            return false;
        }
        if (cost && !player->HasEnoughMoney(cost))
        {
            Notify(player, what + MoneyText(cost) + ".");
            return false;
        }
        return true;
    }

    // The set's own owner and GMs can delete it (Chris, 2026-12-29): any character of the account that saved it.
    bool MayDelete(Player* player, uint32 ownerAccount)
    {
        return ownerAccount == player->GetSession()->GetAccountId() || player->GetSession()->GetSecurity() >= SEC_GAMEMASTER;
    }

    uint32 FreeSetId(std::vector<SetSummary> const& sets)
    {
        uint32 id = 1;
        while (std::any_of(sets.begin(), sets.end(), [id](SetSummary const& s) { return s.id == id; }))
            ++id;
        return id;
    }

    bool SameName(std::string const& a, std::string const& b)
    {
        return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](char x, char y) { return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y)); });
    }

    bool NameTaken(std::vector<SetSummary> const& sets, std::string const& name, uint32 exceptId)
    {
        for (SetSummary const& s : sets)
        {
            if (s.id != exceptId && SameName(s.name, name))
                return true;
        }
        return false;
    }

    // The name itself, or with the first number behind it that is free: "Raid 2".
    std::string FreeName(std::vector<SetSummary> const& sets, std::string const& name)
    {
        std::string free = name;
        for (uint32 n = 2; NameTaken(sets, free, 0); ++n)
        {
            std::string const suffix = " " + std::to_string(n);
            free = Trim(name.substr(0, NAME_MAX_LENGTH - suffix.size())) + suffix;
        }
        return free;
    }

    // Tells the player why a typed name cannot be used; true when it can. exceptId: the set being renamed.
    bool NameAllowed(Player* player, std::vector<SetSummary> const& sets, std::string const& name, uint32 exceptId)
    {
        if (!IsValidSetName(name))
        {
            Notify(player, "A set name is 1 to 24 letters, digits, spaces, or - _ ( ) / + . ,");
            return false;
        }
        if (NameTaken(sets, name, exceptId))
        {
            Notify(player, "You already have a set named " + name + ".");
            return false;
        }
        return true;
    }
}

namespace TofuTalentSets
{
    void LoadConfig()
    {
        g_Config.enable = sConfigMgr->GetOption<bool>("TofuCharServices.TalentSets.Enable", false);
        g_Config.loadCost = sConfigMgr->GetOption<uint32>("TofuCharServices.TalentSets.LoadCost", 0);
        g_Config.resetCost = sConfigMgr->GetOption<uint32>("TofuCharServices.TalentSets.ResetCost", 0);
        g_Config.botPrefix = sConfigMgr->GetOption<std::string>("TofuCharServices.Migrate.ExcludedAccountPrefix", "RND");
        g_Config.includeGlyphs = sConfigMgr->GetOption<bool>("TofuCharServices.TalentSets.IncludeGlyphs", true);
        g_Config.includeBars = sConfigMgr->GetOption<bool>("TofuCharServices.TalentSets.IncludeActionBars", true);
        g_Config.clearOwnBuffs = sConfigMgr->GetOption<bool>("TofuCharServices.TalentSets.ClearOwnBuffs", true);

        // Only parsed here: config loads before the spell store (World::SetInitialWorldSettings), so StartLoadCooldowns
        // skips an id that is not a spell.
        std::vector<uint32> cooldownOnLoad;
        std::string const list = sConfigMgr->GetOption<std::string>("TofuCharServices.TalentSets.CooldownOnLoadSpells", "11958 23989 14185");
        for (std::string_view token : Acore::Tokenize(list, ' ', false))
        {
            Optional<uint32> spellId = Acore::StringTo<uint32>(token);
            if (!spellId)
            {
                LOG_ERROR("module", "mod-tofu-character-services: TofuCharServices.TalentSets.CooldownOnLoadSpells has '{}', which is not a number; it is ignored.", token);
                continue;
            }
            cooldownOnLoad.push_back(*spellId);
        }
        g_Config.cooldownOnLoad = std::move(cooldownOnLoad);
    }

    bool IsEnabled()
    {
        return g_Config.enable;
    }

    std::string StatusText()
    {
        if (!g_Config.enable)
            return "talent sets off";
        return "talent sets on (load " + std::to_string(g_Config.loadCost) + "c, reset " + std::to_string(g_Config.resetCost) + "c, glyphs " + (g_Config.includeGlyphs ? "on" : "off") + ", bars " + (g_Config.includeBars ? "on" : "off") + ", clear own buffs " + (g_Config.clearOwnBuffs ? "on" : "off") + ", " + std::to_string(g_Config.cooldownOnLoad.size()) + " cooldown-on-load spells)";
    }

    uint32 LoadCost()
    {
        return g_Config.loadCost;
    }

    uint32 ResetCost()
    {
        return g_Config.resetCost;
    }

    std::vector<Summary> List(Player* player, Scope scope)
    {
        std::vector<Summary> list;
        if (!g_Config.enable || IsBot(player))
            return list;

        uint32 const guid = player->GetGUID().GetCounter();
        std::string const filter = OwnerFilter(player->getClass(), scope == Scope::Account ? player->GetSession()->GetAccountId() : 0, scope == Scope::Character ? guid : 0);
        std::vector<BuildData> const saved = SavedBuilds(filter);
        uint32 const activeId = ActiveSetId(player);
        TalentMap const mine = CaptureTalents(player);

        auto add = [&](BuildData const& build, bool active)
        {
            list.push_back({ build.ownerGuid, build.setId, build.name, build.ownerName, build.ownerLevel, PointsByTree(build.talents), active, build.setId && MayDelete(player, build.ownerAccount), {} });
        };

        // What a level 80 uses right now is left out when it is one of that character's saved sets, which is listed already.
        std::vector<BuildData> builds;
        if (scope != Scope::Character)
        {
            std::set<std::pair<uint32, TalentMap>> listed;
            for (BuildData const& build : saved)
                listed.emplace(build.ownerGuid, build.talents);
            std::vector<BuildData> current = CurrentBuilds(filter);
            if (scope == Scope::Server)
                SeeCurrent(current, filter);
            for (BuildData& build : current)
                if (!listed.count({ build.ownerGuid, build.talents }))
                    builds.push_back(std::move(build));
        }
        builds.insert(builds.end(), saved.begin(), saved.end());

        if (scope != Scope::Server)
        {
            for (BuildData const& build : builds)
                add(build, build.setId && build.ownerGuid == guid && build.setId == activeId && build.talents == mine);
            return list;
        }

        // Equal builds once, under the first one's name. What was taken from another character comes after what was not, when both are as old.
        std::stable_sort(builds.begin(), builds.end(), [](BuildData const& a, BuildData const& b)
        {
            return std::tie(a.since, a.taken, a.ownerName, a.ownerGuid, a.setId) < std::tie(b.since, b.taken, b.ownerName, b.ownerGuid, b.setId);
        });
        std::map<TalentMap, std::size_t> first;
        for (BuildData const& build : builds)
        {
            auto const [itr, isNew] = first.try_emplace(build.talents, list.size());
            if (isNew)
            {
                add(build, build.talents == mine);
                continue;
            }
            Summary& row = list[itr->second];
            if (!SameName(row.name, build.name) && std::none_of(row.otherNames.begin(), row.otherNames.end(), [&build](std::string const& name) { return SameName(name, build.name); }))
                row.otherNames.push_back(build.name);
        }
        std::stable_sort(list.begin(), list.end(), [](Summary const& a, Summary const& b)
        {
            return std::lexicographical_compare(a.name.begin(), a.name.end(), b.name.begin(), b.name.end(), [](char x, char y) { return std::tolower(static_cast<unsigned char>(x)) < std::tolower(static_cast<unsigned char>(y)); });
        });
        return list;
    }

    std::string Equipped(Player* player)
    {
        if (!g_Config.enable || IsBot(player))
            return "";
        uint32 const guid = player->GetGUID().GetCounter();
        TalentMap const mine = CaptureTalents(player);
        if (uint32 const id = ActiveSetId(player))
            if (std::optional<SetData> set = LoadSet(guid, id, false))
                if (set->talents == mine)
                    return set->name;
        if (QueryResult result = CharacterDatabase.Query("SELECT name, talents FROM tofu_talent_equipped WHERE guid = {} AND spec = {}", guid, uint32(player->GetActiveSpec())))
            if ((*result)[1].Get<std::string>() == TalentText(mine))
                return (*result)[0].Get<std::string>();
        return "";
    }

    std::vector<Talent> Describe(Player* player, uint32 ownerGuid, uint32 id)
    {
        std::vector<Talent> talents;
        if (!g_Config.enable || IsBot(player))
            return talents;
        if (std::optional<BuildData> build = FindBuild(player, ownerGuid, id))
            for (auto const& [talentId, rank] : build->talents)
                talents.push_back({ talentId, uint32(rank) + 1 });
        return talents;
    }

    std::vector<uint32> Glyphs(Player* player, uint32 ownerGuid, uint32 id)
    {
        std::vector<uint32> spells;
        if (!g_Config.enable || !g_Config.includeGlyphs || IsBot(player) || !id || ownerGuid != player->GetGUID().GetCounter())
            return spells;
        if (std::optional<SetData> set = LoadSet(ownerGuid, id, false))
            for (uint32 glyphId : set->glyphs)
            {
                GlyphPropertiesEntry const* glyph = glyphId ? sGlyphPropertiesStore.LookupEntry(glyphId) : nullptr;
                spells.push_back(glyph ? glyph->SpellId : 0);
            }
        return spells;
    }

    void Load(Player* player, uint32 ownerGuid, uint32 id)
    {
        if (!g_Config.enable || !MayChange(player, g_Config.loadCost, "Loading a talent set costs "))
            return;

        // The set being left keeps the buttons, glyphs, and pet it had.
        SyncActiveSet(player);

        LoadPlan plan;
        plan.cost = g_Config.loadCost;
        uint32 const guid = player->GetGUID().GetCounter();
        if (id && (!ownerGuid || ownerGuid == guid))
        {
            std::optional<SetData> set = LoadSet(guid, id, true);
            if (!set)
            {
                Notify(player, "That talent set no longer exists.");
                return;
            }
            if (set->classId != player->getClass())
            {
                Notify(player, "That talent set belongs to another class.");
                return;
            }
            plan.set = std::move(*set);
            plan.own = true;
        }
        else
        {
            std::optional<BuildData> build = FindBuild(player, ownerGuid, id);
            if (!build || build->talents.empty())
            {
                Notify(player, "That talent set no longer exists.");
                return;
            }
            plan.set.name = build->name;
            plan.set.classId = player->getClass();
            plan.set.talents = std::move(build->talents);
        }
        ApplyLoad(player, plan);
    }

    void Reset(Player* player)
    {
        if (!g_Config.enable || !MayChange(player, g_Config.resetCost, "Unlearning your talents costs "))
            return;
        if (CaptureTalents(player).empty())
        {
            Notify(player, "You have no talents to unlearn.");
            return;
        }
        SyncActiveSet(player);
        LoadPlan plan;
        plan.reset = true;
        plan.cost = g_Config.resetCost;
        ApplyLoad(player, plan);
    }

    // Saves another character's build among this one's sets: its talents and name, with the glyphs, bars, and pet this character has now.
    void Copy(Player* player, uint32 ownerGuid, uint32 id)
    {
        if (!g_Config.enable || IsBot(player))
            return;
        std::optional<BuildData> build = FindBuild(player, ownerGuid, id);
        if (!build)
        {
            Notify(player, "That talent set no longer exists.");
            return;
        }
        std::vector<SetSummary> const sets = LoadSummaries(player->GetGUID().GetCounter());
        std::string const name = FreeName(sets, build->name);
        WriteSet(player, FreeSetId(sets), name, &build->talents);
        Notify(player, "Saved a copy as " + name + ".");
    }

    // The price in the class trainers' own menu (menu 0, which every trainer without one of its own shows), so both always cost the same.
    std::optional<uint32> DualSpecCost()
    {
        if (!g_Config.enable)
            return std::nullopt;
        auto const options = sObjectMgr->GetGossipMenuItemsMapBounds(0);
        for (auto itr = options.first; itr != options.second; ++itr)
            if (itr->second.OptionType == GOSSIP_OPTION_LEARNDUALSPEC)
                return itr->second.BoxMoney;
        return std::nullopt;
    }

    uint32 DualSpecLevel()
    {
        return sWorld->getIntConfig(CONFIG_MIN_DUALSPEC_LEVEL);
    }

    // As GOSSIP_OPTION_LEARNDUALSPEC in Player::OnGossipSelect.
    void LearnDualSpec(Player* player)
    {
        if (IsBot(player))
            return;
        std::optional<uint32> const cost = DualSpecCost();
        if (!cost)
            Notify(player, "Dual Talent Specialization is not offered here.");
        else if (player->GetSpecsCount() > 1)
            Notify(player, "You already have a Dual Talent Specialization.");
        else if (player->GetLevel() < DualSpecLevel())
            Notify(player, "Dual Talent Specialization opens at level " + std::to_string(DualSpecLevel()) + ".");
        else if (!player->IsAlive())
            Notify(player, "You cannot do that while you are dead.");
        else if (!player->HasEnoughMoney(*cost))
            Notify(player, "A Dual Talent Specialization costs " + MoneyText(*cost) + ".");
        else
        {
            player->CastSpell(player, SPELL_TEACH_DUAL_SPEC, true, nullptr, nullptr, player->GetGUID());
            player->CastSpell(player, SPELL_LEARN_DUAL_SPEC, true, nullptr, nullptr, player->GetGUID());
            if (player->GetSpecsCount() < 2)
            {
                Notify(player, "That did not work. Nothing was charged. Try again in a moment.");
                return;
            }
            player->ModifyMoney(-int32(*cost));
            LOG_INFO("module", "mod-tofu-character-services: {} (guid {}) learned dual specialization for {} copper.", player->GetName(), player->GetGUID().GetCounter(), *cost);
            Notify(player, "You have learned Dual Talent Specialization.");
        }
    }

    void Overwrite(Player* player, uint32 id)
    {
        if (!g_Config.enable || IsBot(player))
            return;
        if (std::optional<SetData> set = LoadSet(player->GetGUID().GetCounter(), id, false))
        {
            WriteSet(player, id, set->name);
            Notify(player, "Saved your current talents as " + set->name + ".");
        }
        else
            Notify(player, "That talent set no longer exists.");
    }

    void Delete(Player* player, uint32 ownerGuid, uint32 id)
    {
        if (!g_Config.enable || IsBot(player))
            return;
        // Of any class: a GM is not held to the list's.
        QueryResult result = CharacterDatabase.Query("SELECT s.name, c.name, c.account FROM tofu_talent_set s JOIN characters c ON c.guid = s.guid WHERE s.guid = {} AND s.set_id = {}", ownerGuid, id);
        if (!result)
        {
            Notify(player, "That talent set no longer exists.");
            return;
        }
        std::string const name = (*result)[0].Get<std::string>();
        std::string const ownerName = (*result)[1].Get<std::string>();
        if (!MayDelete(player, (*result)[2].Get<uint32>()))
        {
            Notify(player, "Only the player who saved that talent set can delete it.");
            return;
        }
        DeleteSet(ownerGuid, id);
        if (Player* owner = ObjectAccessor::FindPlayerByLowGUID(ownerGuid))
            for (uint8 spec = 0; spec < MAX_TALENT_SPECS; ++spec)
                if (owner->GetPlayerSetting(SETTING_SOURCE, SETTING_ACTIVE_SET + spec).value == id)
                    owner->UpdatePlayerSetting(SETTING_SOURCE, SETTING_ACTIVE_SET + spec, 0);
        LOG_INFO("module", "mod-tofu-character-services: {} (guid {}) deleted talent set {} '{}' of {} (guid {}).", player->GetName(), player->GetGUID().GetCounter(), id, name, ownerName, ownerGuid);
        Notify(player, "Deleted " + name + ".");
    }

    void SaveNew(Player* player, std::string const& typed)
    {
        if (!g_Config.enable || IsBot(player))
            return;
        std::vector<SetSummary> const sets = LoadSummaries(player->GetGUID().GetCounter());
        std::string name = Trim(typed);
        if (name.empty())
            name = FreeName(sets, DefaultName(player->GetName(), CaptureTalents(player)));
        else if (!NameAllowed(player, sets, name, 0))
            return;
        WriteSet(player, FreeSetId(sets), name);
        Notify(player, "Saved your current talents as " + name + ".");
    }

    void Rename(Player* player, uint32 id, std::string const& typed)
    {
        if (!g_Config.enable || IsBot(player))
            return;
        uint32 const guid = player->GetGUID().GetCounter();
        std::string const name = Trim(typed);
        if (!NameAllowed(player, LoadSummaries(guid), name, id))
            return;
        std::optional<SetData> set = LoadSet(guid, id, false);
        if (!set)
        {
            Notify(player, "That talent set no longer exists.");
            return;
        }
        CharacterDatabase.DirectExecute("UPDATE tofu_talent_set SET name = '{}' WHERE guid = {} AND set_id = {}", name, guid, id);
        Notify(player, "Renamed " + set->name + " to " + name + ".");
    }
}

namespace
{
    class TofuTalentSetsPlayerScript : public PlayerScript
    {
    public:
        TofuTalentSetsPlayerScript() : PlayerScript("TofuTalentSetsPlayerScript", { PLAYERHOOK_ON_DELETE_FROM_DB, PLAYERHOOK_ON_LOGOUT }) { }

        // Runs inside the core's character-delete transaction, so the sets go with the character (the core reuses the
        // GUID of a deleted newest character after a restart).
        void OnPlayerDeleteFromDB(CharacterDatabaseTransaction trans, uint32 guid) override
        {
            // Off: the tables may not exist (a missing table stops the worldserver); the startup purge catches up.
            if (!g_Config.enable)
                return;
            trans->Append("DELETE FROM tofu_talent_set WHERE guid = {}", guid);
            trans->Append("DELETE FROM tofu_talent_set_talent WHERE guid = {}", guid);
            trans->Append("DELETE FROM tofu_talent_set_action WHERE guid = {}", guid);
            trans->Append("DELETE FROM tofu_talent_set_pet_talent WHERE guid = {}", guid);
            trans->Append("DELETE FROM tofu_talent_set_pet_bar WHERE guid = {}", guid);
            trans->Append("DELETE FROM tofu_talent_equipped WHERE guid = {}", guid);
            trans->Append("DELETE FROM tofu_talent_seen WHERE guid = {}", guid);
        }

        // The pet is already removed when this runs (WorldSession::LogoutPlayer), so only bars and glyphs are synced.
        void OnPlayerLogout(Player* player) override
        {
            if (!player)
                return;
            {
                std::lock_guard<std::mutex> lock(g_PendingPetsMutex);
                g_PendingPets.erase(player->GetGUID().GetCounter());
            }
            if (g_Config.enable && !IsBot(player))
            {
                SyncActiveSet(player);
                SeeCurrent(player);
            }
        }
    };

    class TofuTalentSetsPetScript : public PetScript
    {
    public:
        TofuTalentSetsPetScript() : PetScript("TofuTalentSetsPetScript", { PETHOOK_ON_PET_ADD_TO_WORLD }) { }

        void OnPetAddToWorld(Pet* pet) override
        {
            if (!g_Config.enable || !pet || pet->getPetType() != HUNTER_PET || !pet->GetCharmInfo())
                return;
            Player* owner = pet->GetOwner();
            if (!owner || IsBot(owner))
                return;

            // A moment later, from the owner's own update, once the pet is fully in the world.
            ObjectGuid const petGuid = pet->GetGUID();
            uint32 const petNumber = pet->GetCharmInfo()->GetPetNumber();
            owner->m_Events.AddEventAtOffset([owner, petGuid, petNumber]()
            {
                Pet* current = owner->GetPet();
                if (!g_Config.enable || !current || current->GetGUID() != petGuid || !current->IsInWorld())
                    return;
                uint32 const guid = owner->GetGUID().GetCounter();
                {
                    std::lock_guard<std::mutex> lock(g_PendingPetsMutex);
                    auto itr = g_PendingPets.find(guid);
                    if (itr == g_PendingPets.end() || !itr->second.erase(petNumber))
                        return;
                    if (itr->second.empty())
                        g_PendingPets.erase(itr);
                }
                uint32 const id = ActiveSetId(owner);
                if (!id)
                    return;
                std::optional<SetData> set = LoadSet(guid, id, false);
                if (!set || set->talents != CaptureTalents(owner))
                    return;
                if (std::optional<PetData> data = LoadPet(guid, id, petNumber))
                    ApplyPet(owner, current, *data);
            }, 500ms);
        }
    };

    class TofuTalentSetsWorldScript : public WorldScript
    {
    public:
        TofuTalentSetsWorldScript() : WorldScript("TofuTalentSetsWorldScript", { WORLDHOOK_ON_STARTUP }) { }

        // Sets of characters deleted while the module was off, and pets that no longer exist.
        void OnStartup() override
        {
            if (!g_Config.enable)
                return;
            for (char const* table : { "tofu_talent_set", "tofu_talent_set_talent", "tofu_talent_set_action", "tofu_talent_set_pet_talent", "tofu_talent_set_pet_bar", "tofu_talent_equipped", "tofu_talent_seen" })
                CharacterDatabase.DirectExecute("DELETE t FROM {} t LEFT JOIN characters c ON c.guid = t.guid WHERE c.guid IS NULL", table);
            // A hunter pet in the Journal's stable (mod-forever-journal) has no character_pet row until it is taken out, and keeps its sets. Without that module the table is missing.
            std::string const stored = CharacterDatabase.Query("SHOW TABLES LIKE 'mod_forever_journal_tofu_stable_pet'") ? " AND NOT EXISTS (SELECT 1 FROM mod_forever_journal_tofu_stable_pet s WHERE s.id = t.pet_number)" : "";
            for (char const* table : { "tofu_talent_set_pet_talent", "tofu_talent_set_pet_bar" })
                CharacterDatabase.DirectExecute("DELETE t FROM {} t LEFT JOIN character_pet p ON p.id = t.pet_number WHERE p.id IS NULL{}", table, stored);
        }
    };
}

void TofuTalentSets::AddScripts()
{
    new TofuTalentSetsPlayerScript();
    new TofuTalentSetsPetScript();
    new TofuTalentSetsWorldScript();
}

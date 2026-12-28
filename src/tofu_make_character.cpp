/*
 * mod-tofu-character-services: makechar (see tofu_make_character.h).
 *
 * makechar <account> <name> <class> <race> <gender> <skin> <face> <hairstyle> <hair color> <facial style>
 *
 * What WorldSession::HandleCharCreateOpcode does for the creation screen, with a headless session of the account in place of the player's. The core never checks a look, so this does: every number must be one that the creation screen or a barber shop offers for that race, gender, and class.
 */

#include "tofu_make_character.h"

#include "AccountMgr.h"
#include "CharacterCache.h"
#include "Chat.h"
#include "CommandScript.h"
#include "DBCStores.h"
#include "DatabaseEnv.h"
#include "Log.h"
#include "MotionMaster.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "Util.h"
#include "World.h"
#include "WorldConfig.h"
#include "WorldSession.h"

#include <memory>
#include <optional>
#include <string>
#include <utility>

using namespace Acore::ChatCommands;

namespace
{
    using NamedId = std::pair<std::string_view, uint8>;

    constexpr NamedId RACES[] = { { "human", RACE_HUMAN }, { "orc", RACE_ORC }, { "dwarf", RACE_DWARF }, { "nightelf", RACE_NIGHTELF }, { "undead", RACE_UNDEAD_PLAYER }, { "tauren", RACE_TAUREN }, { "gnome", RACE_GNOME }, { "troll", RACE_TROLL }, { "bloodelf", RACE_BLOODELF }, { "draenei", RACE_DRAENEI } };
    constexpr NamedId CLASSES[] = { { "warrior", CLASS_WARRIOR }, { "paladin", CLASS_PALADIN }, { "hunter", CLASS_HUNTER }, { "rogue", CLASS_ROGUE }, { "priest", CLASS_PRIEST }, { "deathknight", CLASS_DEATH_KNIGHT }, { "shaman", CLASS_SHAMAN }, { "mage", CLASS_MAGE }, { "warlock", CLASS_WARLOCK }, { "druid", CLASS_DRUID } };
    constexpr NamedId GENDERS[] = { { "male", GENDER_MALE }, { "female", GENDER_FEMALE } };

    // CharSections.dbc's flag of a row the barber shop offers; the core names only 0x1 (creation) and 0x4 (Death Knight).
    constexpr uint32 SECTION_FLAG_BARBER = 0x2;

    // BarberShopStyle.dbc's type of facial hair, which is also horns, earrings, tusks, and markings.
    constexpr uint32 BARBER_FACIAL_STYLE = 2;

    struct Look
    {
        uint8 skin;
        uint8 face;
        uint8 hairStyle;
        uint8 hairColor;
        uint8 facialStyle;
    };

    template <std::size_t N>
    std::optional<uint8> FindId(NamedId const (&list)[N], std::string const& text)
    {
        for (NamedId const& entry : list)
            if (StringEqualI(entry.first, text))
                return entry.second;
        return std::nullopt;
    }

    template <std::size_t N>
    std::string Names(NamedId const (&list)[N])
    {
        std::string names;
        for (NamedId const& entry : list)
        {
            if (!names.empty())
                names += ", ";
            names += entry.first;
        }
        return names;
    }

    bool HasSection(uint8 race, uint8 gender, uint8 classId, CharSectionType section, uint8 variation, uint8 color)
    {
        for (CharSectionsEntry const* row : sCharSectionsStore)
            if (row->RaceID == race && row->SexID == gender && row->BaseSection == uint32(section) && row->VariationIndex == variation && row->ColorIndex == color && (row->Flags & (SECTION_FLAG_PLAYER | SECTION_FLAG_BARBER)) && (classId == CLASS_DEATH_KNIGHT || !(row->Flags & SECTION_FLAG_DEATH_KNIGHT)))
                return true;
        return false;
    }

    // Many facial styles are a mesh with no picture of their own, so CharSections.dbc does not list them all, and the barber shop does.
    bool HasFacialStyle(uint8 race, uint8 gender, uint8 style)
    {
        for (BarberShopStyleEntry const* row : sBarberShopStyleStore)
            if (row->type == BARBER_FACIAL_STYLE && row->race == race && row->gender == gender && row->hair_id == style)
                return true;
        return false;
    }

    // What is wrong with the look, or nothing.
    std::string LookProblem(uint8 race, uint8 gender, uint8 classId, Look const& look)
    {
        if (!HasSection(race, gender, classId, SECTION_TYPE_SKIN, 0, look.skin))
            return Acore::StringFormat("There is no skin {} for that race, gender, and class.", look.skin);
        if (!HasSection(race, gender, classId, SECTION_TYPE_FACE, look.face, look.skin))
            return Acore::StringFormat("There is no face {} with skin {} for that race, gender, and class.", look.face, look.skin);
        if (!HasSection(race, gender, classId, SECTION_TYPE_HAIR, look.hairStyle, look.hairColor))
            return Acore::StringFormat("There is no hairstyle {} with hair color {} for that race, gender, and class.", look.hairStyle, look.hairColor);
        if (!HasFacialStyle(race, gender, look.facialStyle))
            return Acore::StringFormat("There is no facial style {} for that race and gender.", look.facialStyle);
        return "";
    }
}

class TofuMakeCharacterCommandScript : public CommandScript
{
public:
    TofuMakeCharacterCommandScript() : CommandScript("TofuMakeCharacterCommandScript") { }

    ChatCommandTable GetCommands() const override
    {
        static ChatCommandTable commandTable =
        {
            { "makechar", HandleMakeCharacterCommand, SEC_ADMINISTRATOR, Console::Yes }
        };

        return commandTable;
    }

    static bool HandleMakeCharacterCommand(ChatHandler* handler, std::string accountName, std::string name, std::string className, std::string raceName, std::string genderName, uint8 skin, uint8 face, uint8 hairStyle, uint8 hairColor, uint8 facialStyle)
    {
        auto refuse = [handler, &name](std::string const& why)
        {
            handler->SendErrorMessage(Acore::StringFormat("{} was not made. {}", name, why), false);
            return false;
        };

        std::optional<uint8> const classId = FindId(CLASSES, className);
        if (!classId)
            return refuse("The class is one of: " + Names(CLASSES) + ".");
        std::optional<uint8> const race = FindId(RACES, raceName);
        if (!race)
            return refuse("The race is one of: " + Names(RACES) + ".");
        std::optional<uint8> const gender = FindId(GENDERS, genderName);
        if (!gender)
            return refuse("The gender is male or female.");
        if (!sObjectMgr->GetPlayerInfo(*race, *classId))
            return refuse("The server does not have that race and class together.");

        Look const look{ skin, face, hairStyle, hairColor, facialStyle };
        if (std::string const problem = LookProblem(*race, *gender, *classId, look); !problem.empty())
            return refuse(problem);

        if (!normalizePlayerName(name) || ObjectMgr::CheckPlayerName(name, true) != CHAR_NAME_SUCCESS)
            return refuse("The server does not allow that name.");
        if (!sCharacterCache->GetCharacterGuidByName(name).IsEmpty())
            return refuse("The name is taken.");

        Utf8ToUpperOnlyLatin(accountName);
        uint32 const accountId = AccountMgr::GetId(accountName);
        if (!accountId)
            return refuse("There is no account with that name.");

        uint32 characters = 0;
        uint32 deathKnights = 0;
        bool sameRace = false;
        if (QueryResult result = CharacterDatabase.Query("SELECT race, class FROM characters WHERE account = {}", accountId))
        {
            do
            {
                Field* fields = result->Fetch();
                ++characters;
                sameRace = sameRace || fields[0].Get<uint8>() == *race;
                if (fields[1].Get<uint8>() == CLASS_DEATH_KNIGHT)
                    ++deathKnights;
            } while (result->NextRow());
        }
        if (characters >= sWorld->getIntConfig(CONFIG_CHARACTERS_PER_REALM))
            return refuse("The account is full.");
        if (*classId == CLASS_DEATH_KNIGHT && deathKnights >= sWorld->getIntConfig(CONFIG_HEROIC_CHARACTERS_PER_REALM))
            return refuse("The account has all the death knights it may have.");
        if (!sScriptMgr->CanAccountCreateCharacter(accountId, *race, *classId))
            return refuse("A module does not allow that character on the account.");

        // The character points at its session until it is gone, so the session is declared first.
        WorldSession session(accountId, std::string(accountName), 0, nullptr, SEC_PLAYER, EXPANSION_WRATH_OF_THE_LICH_KING, time_t(0), sWorld->GetDefaultDbcLocale(), 0, false, false, 0);
        std::unique_ptr<Player, void (*)(Player*)> character(new Player(&session), [](Player* made)
        {
            // As the core: only a character that was created has something to clean up.
            if (made->HasAtLoginFlag(AT_LOGIN_FIRST))
                made->CleanupsBeforeDelete();
            delete made;
        });

        CharacterCreateInfo info(name, *race, *classId, *gender, look.skin, look.face, look.hairStyle, look.hairColor, look.facialStyle);
        character->GetMotionMaster()->Initialize();
        if (!character->Create(sObjectMgr->GetGenerator<HighGuid::Player>().Generate(), &info))
            return refuse("The core could not create it; Errors.log says why.");

        uint32 const skipCinematics = sWorld->getIntConfig(CONFIG_SKIP_CINEMATICS);
        if (skipCinematics == 2 || (skipCinematics == 1 && sameRace))
            character->setCinematic(1);
        character->SetAtLoginFlag(AT_LOGIN_FIRST);

        // On the worker connection, as the core's own creation: a new character's statements do not exist on a synchronous one, and sending them there stops the server. Waited for, so that a pasted list counts its own characters.
        CharacterDatabaseTransaction transaction = CharacterDatabase.BeginTransaction();
        character->SaveToDB(transaction, true, false);
        if (!CharacterDatabase.AsyncCommitTransaction(transaction).m_future.get())
            return refuse("The database did not take it; Errors.log says why.");

        uint32 const guid = character->GetGUID().GetCounter();
        sScriptMgr->OnPlayerCreate(character.get());
        sCharacterCache->AddCharacterCacheEntry(character->GetGUID(), accountId, character->GetName(), character->getGender(), character->getRace(), character->getClass(), character->GetLevel());
        sWorld->UpdateRealmCharCount(accountId);

        LOG_INFO("module", "makechar: made {} (guid {}), class {}, race {}, gender {}, look {} {} {} {} {}, on account {}.", name, guid, *classId, *race, *gender, look.skin, look.face, look.hairStyle, look.hairColor, look.facialStyle, accountId);
        handler->PSendSysMessage("Made {}, a level {} {} {}, on account {}.", name, character->GetLevel(), raceName, className, accountName);
        return true;
    }
};

void TofuMakeCharacter::AddScripts()
{
    new TofuMakeCharacterCommandScript();
}

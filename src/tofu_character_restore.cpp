/*
 * mod-tofu-character-services: Restore Character (see tofu_character_restore.h).
 */

#include "tofu_character_restore.h"
#include "tofu_character_shelf.h"

#include "AccountMgr.h"
#include "CharacterCache.h"
#include "Chat.h"
#include "Config.h"
#include "DatabaseEnv.h"
#include "GameTime.h"
#include "Guild.h"
#include "GuildMgr.h"
#include "GuildPackets.h"
#include "Log.h"
#include "ObjectAccessor.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "World.h"
#include "WorldConfig.h"
#include "WorldSession.h"

#if __has_include("ChallengeModes.h")
#include "ChallengeModes.h"
#define TOFU_HAS_CHALLENGE_MODES
#endif

#include <algorithm>

namespace
{
    // Player setting of a restored character: 1 until its first login has made its guild good. A source of its own, because it is written while the character is offline.
    constexpr char SETTING_SOURCE[] = "mod-tofu-character-restore";
    constexpr uint8 SETTING_GUILD_OWED = 0;

    // The client is still loading at the login hook and would drop the invite's window.
    constexpr Milliseconds GUILD_DELAY = 8s;

    bool g_Enable = false;

    void Notify(Player* player, std::string const& text)
    {
        ChatHandler handler(player->GetSession());
        handler.SendNotification(text);
        handler.SendSysMessage(text);
    }

    bool NameTaken(std::string const& name)
    {
        return !sCharacterCache->GetCharacterGuidByName(name).IsEmpty();
    }

    // "Back" and the character's number in letters, so no two characters share one.
    std::string StandInName(uint32 guid)
    {
        std::string name = "Back";
        for (uint32 rest = guid; rest; rest /= 26)
            name += char('a' + rest % 26);
        return name;
    }

    // mod-starter-guild's guild for the character's faction, or null.
    Guild* StarterGuild(Player* player)
    {
        return sGuildMgr->GetGuildById(sConfigMgr->GetOption<uint32>(player->GetTeamId(true) == TEAM_HORDE ? "StarterGuild.Horde" : "StarterGuild.Alliance", 0, false));
    }

    // What Guild::HandleInviteMember sends, without an inviter who is online. The core's own accept and decline handlers do the rest.
    void InviteToStarterGuild(Player* player)
    {
        Guild* guild = StarterGuild(player);
        if (!guild || player->GetGuildIdInvited())
            return;
        uint32 const limit = sWorld->getIntConfig(CONFIG_GUILD_MEMBER_LIMIT);
        std::string master;
        if ((limit && guild->GetMemberCount() >= limit) || !sCharacterCache->GetCharacterNameByGuid(guild->GetLeaderGUID(), master))
        {
            LOG_WARN("module", "mod-tofu-character-services: restore: no invite for {} to guild {}: it is full or has no guild master.", player->GetName(), guild->GetId());
            return;
        }
        player->SetGuildIdInvited(guild->GetId());
        WorldPackets::Guild::GuildInvite invite;
        invite.InviterName = master;
        invite.GuildName = guild->GetName();
        player->SendDirectMessage(invite.Write());
        LOG_INFO("module", "mod-tofu-character-services: restore: {} (guid {}) was invited to guild {} <{}>.", player->GetName(), player->GetGUID().GetCounter(), guild->GetId(), guild->GetName());
    }

    void SettleGuild(Player* player)
    {
        if (!player->GetPlayerSetting(SETTING_SOURCE, SETTING_GUILD_OWED).value)
            return;
        player->UpdatePlayerSetting(SETTING_SOURCE, SETTING_GUILD_OWED, 0);
        if (player->GetGuildId())
            return;
#ifdef TOFU_HAS_CHALLENGE_MODES
        if (sChallengeModes->hasRestrictingChallenge(player))
        {
            sChallengeModes->moveToChallengeGuild(player);
            return;
        }
#endif
        InviteToStarterGuild(player);
    }

    class TofuCharacterRestorePlayerScript : public PlayerScript
    {
    public:
        TofuCharacterRestorePlayerScript() : PlayerScript("TofuCharacterRestorePlayerScript", { PLAYERHOOK_ON_LOGIN }) { }

        // A bot session waits: the character gets its guild when somebody plays it.
        void OnPlayerLogin(Player* player) override
        {
            if (!player || !player->GetSession() || player->GetSession()->IsHeadless() || !player->GetPlayerSetting(SETTING_SOURCE, SETTING_GUILD_OWED).value)
                return;
            ObjectGuid const guid = player->GetGUID();
            player->m_Events.AddEventAtOffset([guid]()
            {
                if (Player* target = ObjectAccessor::FindPlayer(guid))
                    SettleGuild(target);
            }, GUILD_DELAY);
        }
    };
}

void TofuCharacterRestore::LoadConfig()
{
    g_Enable = sConfigMgr->GetOption<bool>("TofuCharServices.Restore.Enable", false);
}

bool TofuCharacterRestore::IsEnabled()
{
    return g_Enable && sWorld->getIntConfig(CONFIG_CHARDELETE_METHOD) == CHAR_DELETE_UNLINK;
}

uint32 TofuCharacterRestore::KeepDays()
{
    return sWorld->getIntConfig(CONFIG_CHARDELETE_KEEP_DAYS);
}

std::string TofuCharacterRestore::StatusText()
{
    return g_Enable ? "restore on" : "restore off";
}

std::vector<TofuCharacterRestore::Deleted> TofuCharacterRestore::List(Player* player)
{
    std::vector<Deleted> list;
    if (!IsEnabled())
        return list;
    uint64 const now = GameTime::GetGameTime().count();
    uint64 const keep = uint64(KeepDays()) * DAY;
    QueryResult result = CharacterDatabase.Query("SELECT CAST(guid AS UNSIGNED), deleteInfos_Name, CAST(level AS UNSIGNED), CAST(race AS UNSIGNED), CAST(gender AS UNSIGNED), CAST(class AS UNSIGNED), CAST(deleteDate AS UNSIGNED) FROM characters WHERE deleteInfos_Account = {} AND deleteDate IS NOT NULL AND deleteInfos_Name IS NOT NULL ORDER BY deleteDate DESC, guid DESC", player->GetSession()->GetAccountId());
    if (!result)
        return list;
    do
    {
        Field* f = result->Fetch();
        uint64 const end = f[6].Get<uint64>() + keep;
        if (keep && end <= now)
            continue;
        Deleted d;
        d.guid = uint32(f[0].Get<uint64>());
        d.name = f[1].Get<std::string>();
        d.level = uint8(f[2].Get<uint64>());
        d.race = uint8(f[3].Get<uint64>());
        d.gender = uint8(f[4].Get<uint64>());
        d.playerClass = uint8(f[5].Get<uint64>());
        d.secondsLeft = keep ? uint32(end - now) : 0;
        d.nameTaken = NameTaken(d.name);
        list.push_back(std::move(d));
    } while (result->NextRow());
    return list;
}

void TofuCharacterRestore::Restore(Player* player, uint32 guid)
{
    if (!IsEnabled())
    {
        Notify(player, "Deleted characters cannot be restored right now.");
        return;
    }
    std::vector<Deleted> const list = List(player);
    auto const found = std::find_if(list.begin(), list.end(), [guid](Deleted const& d) { return d.guid == guid; });
    if (found == list.end())
    {
        Notify(player, "That character can no longer be restored.");
        return;
    }
    uint32 const accountId = player->GetSession()->GetAccountId();
    if (AccountMgr::GetCharactersCount(accountId) >= sWorld->getIntConfig(CONFIG_CHARACTERS_PER_REALM))
    {
        Notify(player, "Your account has no room for another character.");
        return;
    }
    std::string const name = found->nameTaken ? StandInName(guid) : found->name;
    if (NameTaken(name))
    {
        Notify(player, "That character cannot be restored right now. Tell a GM.");
        LOG_ERROR("module", "mod-tofu-character-services: restore: {} (guid {}) was not restored: the stand-in name {} is taken.", found->name, guid, name);
        return;
    }

    // Decided before the character is back on the account, so that it does not count itself.
    bool const listFull = TofuCharacterShelf::IsListFull(accountId);

    // The core's own statement (CHAR_UDP_RESTORE_DELETE_INFO) with the account checked again and the rename flag. Synchronous, because the cache is read from the row next.
    std::string escaped = name;
    CharacterDatabase.EscapeString(escaped);
    CharacterDatabase.DirectExecute("UPDATE characters SET name = '{}', account = {}, deleteDate = NULL, deleteInfos_Name = NULL, deleteInfos_Account = NULL, at_login = at_login | {} WHERE guid = {} AND deleteInfos_Account = {} AND deleteDate IS NOT NULL", escaped, accountId, found->nameTaken ? uint32(AT_LOGIN_RENAME) : 0u, guid, accountId);
    sCharacterCache->RefreshCacheEntry(guid);
    if (sCharacterCache->GetCharacterAccountIdByGuid(ObjectGuid::Create<HighGuid::Player>(guid)) != accountId)
    {
        Notify(player, "That character could not be restored. Tell a GM.");
        LOG_ERROR("module", "mod-tofu-character-services: restore: {} (guid {}) is not back on account {} after the update.", found->name, guid, accountId);
        return;
    }
    sWorld->UpdateRealmCharCount(accountId);
    PlayerSettingsStore::UpdateSetting(guid, SETTING_SOURCE, SETTING_GUILD_OWED, 1);
    if (listFull)
        TofuCharacterShelf::PutRestored(guid);

    LOG_INFO("module", "mod-tofu-character-services: restore: {} (guid {}) restored {} (guid {}, account {}){}{}.", player->GetName(), player->GetGUID().GetCounter(), found->name, guid, accountId, found->nameTaken ? " as " + name + " with a rename" : "", listFull ? ", on the shelf" : "");
    std::string text = found->name + " is restored";
    text += listFull ? ". Your character list is full, so it is on your shelf in My Characters." : " and is on your character screen.";
    if (found->nameTaken)
        text += " Its name was taken: it is called " + name + " until you pick a new one there.";
    Notify(player, text);
}

void TofuCharacterRestore::AddScripts()
{
    new TofuCharacterRestorePlayerScript();
}

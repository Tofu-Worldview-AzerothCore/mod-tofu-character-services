/*
 * mod-tofu-character-services: what other modules may call.
 *
 * mod-forever-journal's Services & Settings and Talents pages (src/JournalTofuServices.cpp there, included behind __has_include) read
 * the state with the functions below and run every button through Act. All of it is for the player's own character and
 * account, except Realm(), which lists names, levels, and classes only,
 * and the talent builds, which every character of a class shares. Call from the world thread.
 *
 * A row is a list of plain values; the caller escapes them for its wire format.
 */

#ifndef TOFU_CHARACTER_SERVICES_API_H
#define TOFU_CHARACTER_SERVICES_API_H

#include <string>
#include <vector>

class Player;

namespace TofuCharServices
{
    using Row = std::vector<std::string>;

    // <key>, <value>, one row for each:
    //   account          the account's name
    //   unstuck          1 when offered; unstuckLeft seconds of cooldown, unstuckPct health and mana on arrival, unstuckTo where it goes now, unstuckNo why not now (empty: it can)
    //   leave            1 when offered; leaveLeft, leaveNo
    //   refresh          1 when offered; refreshNo, refreshCost copper
    //   pending          what waits for the character screen: change (Change Character, or a GM's rename), faction, or empty
    //   changeCost, factionCost copper; migrate 1 when offered
    //   restore          1 when offered; when offered also restoreDays how long a deleted character is kept (0: forever), restoreCount how many can be restored now
    //   aoe, realm       1 on, 0 off, -1 not offered
    //   trackHerbs, trackOre, trackFish, glowHerbs, glowOre, glowQuest    the same for each kind of Node Tracking and Node Glow; when offered also each key with No: why the character gets nothing from it (empty: it does)
    //   xp               the character's rate, or -1 when not offered; xpMax the highest it can pick; when offered also xpNo why the rate cannot change now (empty: it can), xpPaused 1 while experience is paused, xpPauseNo why it cannot be paused, xpPauseCost copper for either
    //   shelf            1 when offered; maxActive
    //   alts             1 when offered
    std::vector<Row> Overview(Player* player);

    // The account's characters in character screen order: <guid>, <name>, <level>, <race>, <gender 0 male 1 female>, <class>, <1 on the shelf>, <1 the character being played>, <1 an autonomous alt>, <1 fallen: it died on Hardcore>.
    std::vector<Row> Roster(Player* player);

    // The account's deleted characters that can still be restored, the last deleted first: <guid>, <name>, <level>, <race>, <gender>, <class>, <seconds left, 0 forever>, <1 its name is taken now>.
    std::vector<Row> DeletedCharacters(Player* player);

    // Every autonomous alt on the realm: <name>, <level>, <class>, <1 in the world now>.
    std::vector<Row> Realm(Player* player);

    // What the Talents page has to know: <1 when offered>, <load cost copper>, <reset cost copper>, <name of the build the active spec has, or empty>, <what Dual Talent Specialization costs in copper, -1 when the character has it or it is not offered>, <the level it opens at>.
    Row TalentState(Player* player);

    // Talent builds of the character's class: scope "c" the character's own sets, "a" those of its account, "s" everyone's; "a" and "s" also what every level 80 uses right now (set 0). "s" has builds with equal talents once, as the first one, sorted by name.
    // <owner guid>, <set, 0 current>, <name>, <owner name>, <owner level>, <points tree 1>, <2>, <3>, <1 in use>, <1 the player may delete it>. After a build of "s", one row for each other name its talents go by: "A", <owner guid>, <set>, <name>.
    std::vector<Row> TalentBuilds(Player* player, std::string const& scope);

    // One build: "T", <Talent.dbc id>, <rank from 1> for each talent; for one of the character's own sets also "G", <slot 1 to 6>, <spell, 0 empty> for each glyph a load puts in.
    std::vector<Row> TalentBuild(Player* player, unsigned int owner, unsigned int set);

    // Runs a button. The answer is a yellow line on screen and in chat, as every service gives. False for an action that does not exist.
    //   change, faction, cancel, unstuck, leave, refresh, xpreset          no values
    //   migrate <account name>, restore <guid>, aoe <1 or 0>, realm <1 or 0>, track <herbs, ore, fish, or all> <1 or 0>, glow <herbs, ore, quest, or all> <1 or 0>, xp <rate>, xppause <1 pause or 0 resume>
    //   order <guid> <up, down, top, or bottom>, shelve <guid>, take <guid>, swap <shelved guid> <listed guid>
    //   setsave <name, or empty for the usual one>, setover <set>, setname <set> <name>    the character's own sets
    //   setload <set> <owner guid>, setcopy <set> <owner guid>, setdel <set> <owner guid>    any build in the lists
    //   talentreset, dualspec          no values
    bool Act(Player* player, std::string const& action, std::string const& a, std::string const& b);
}

#endif

/*
 * mod-auto-gather
 *
 * Auto-shows mining/herb nodes on minimap for players with gathering
 * professions, and auto-gathers those nodes when within range —
 * depositing loot directly into bags with normal skill progression.
 * Also auto-skins dead creatures that have been fully looted.
 */

#include "Chat.h"
#include "CommandScript.h"
#include "Config.h"
#include "Creature.h"
#include "DataMap.h"
#include "DBCStores.h"
#include "GridNotifiers.h"
#include "GridNotifiersImpl.h"
#include "CellImpl.h"
#include "Log.h"
#include "LootMgr.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "SharedDefines.h"
#include "Spell.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "WorldSession.h"
#include <string>

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

static bool     cfgEnable           = true;
static bool     cfgAnnounce         = true;
static bool     cfgAutoTrack        = true;
static bool     cfgAutoLoot         = true;
static float    cfgLootRange        = 10.0f;
static uint32   cfgScanIntervalMs   = 1000;
static bool     cfgAllowInCombat    = false;
static bool     cfgAllowWhileMounted = true;
static bool     cfgTrackFishing     = false;

// Tracking bit values resolved from DBC at startup
static uint32 herbTrackBit = 0;
static uint32 mineTrackBit = 0;
static uint32 fishTrackBit = 0;

// ---------------------------------------------------------------------------
// Per-player timer state (stored on Player::CustomData)
// ---------------------------------------------------------------------------

struct AutoGatherPlayerData : public DataMap::Base
{
    uint32 scanTimer = 0;
};

// ===========================================================================
//  GAMEOBJECT GATHERING (Mining / Herbalism)
// ===========================================================================

// ---------------------------------------------------------------------------
// Gatherable node check functor (for GameObjectListSearcher)
// ---------------------------------------------------------------------------

class GatherableNodeInRange
{
public:
    GatherableNodeInRange(Player const* player, float range)
        : _player(player), _range(range) {}

    bool operator()(GameObject* go)
    {
        if (!go || !go->isSpawned() || go->getLootState() != GO_READY)
            return false;

        if (!_player->IsWithinDist(go, _range, false))
            return false;

        // Only chest-type game objects (herbs, ore veins, etc.)
        if (go->GetGoType() != GAMEOBJECT_TYPE_CHEST)
            return false;

        uint32 lockId = go->GetGOInfo()->GetLockId();
        if (!lockId)
            return false;

        LockEntry const* lockEntry = sLockStore.LookupEntry(lockId);
        if (!lockEntry)
            return false;

        for (uint8 i = 0; i < MAX_LOCK_CASE; ++i)
        {
            if (lockEntry->Type[i] != LOCK_KEY_SKILL)
                continue;

            uint32 lockType = lockEntry->Index[i];
            if (lockType != LOCKTYPE_HERBALISM && lockType != LOCKTYPE_MINING)
                continue;

            SkillType skillId = SkillByLockType(LockType(lockType));
            if (skillId == SKILL_NONE)
                continue;

            // Player must have the skill at the required level
            if (_player->GetSkillValue(skillId) < lockEntry->Skill[i])
                continue;

            return true;
        }

        return false;
    }

private:
    Player const* _player;
    float _range;
};

// ---------------------------------------------------------------------------
// Core: resolve lock info for a game object
// ---------------------------------------------------------------------------

static bool GetGatherInfo(GameObject* go, Player* player,
                          SkillType& outSkillId, uint32& outReqSkill)
{
    uint32 lockId = go->GetGOInfo()->GetLockId();
    if (!lockId)
        return false;

    LockEntry const* lockEntry = sLockStore.LookupEntry(lockId);
    if (!lockEntry)
        return false;

    for (uint8 i = 0; i < MAX_LOCK_CASE; ++i)
    {
        if (lockEntry->Type[i] != LOCK_KEY_SKILL)
            continue;

        uint32 lockType = lockEntry->Index[i];
        if (lockType != LOCKTYPE_HERBALISM && lockType != LOCKTYPE_MINING)
            continue;

        SkillType skillId = SkillByLockType(LockType(lockType));
        if (skillId == SKILL_NONE)
            continue;

        if (player->GetSkillValue(skillId) < lockEntry->Skill[i])
            continue;

        outSkillId = skillId;
        outReqSkill = lockEntry->Skill[i];
        return true;
    }

    return false;
}

// ---------------------------------------------------------------------------
// Store all items from a Loot object into a player's bags.
// Returns false if any item cannot fit (pre-check prevents partial loot).
// ---------------------------------------------------------------------------

static bool AutoStoreLoot(Player* player, Loot& loot)
{
    // Pre-check bag space for ALL items before committing
    for (auto const& li : loot.items)
    {
        if (li.is_looted)
            continue;

        ItemPosCountVec dest;
        if (player->CanStoreNewItem(NULL_BAG, NULL_SLOT, dest, li.itemid, li.count) != EQUIP_ERR_OK)
            return false;
    }

    for (auto const& qi : loot.quest_items)
    {
        if (qi.is_looted)
            continue;

        ItemPosCountVec dest;
        if (player->CanStoreNewItem(NULL_BAG, NULL_SLOT, dest, qi.itemid, qi.count) != EQUIP_ERR_OK)
            return false;
    }

    // Store regular items
    for (auto const& li : loot.items)
    {
        if (li.is_looted)
            continue;

        ItemPosCountVec dest;
        player->CanStoreNewItem(NULL_BAG, NULL_SLOT, dest, li.itemid, li.count);

        Item* item = player->StoreNewItem(dest, li.itemid, true, li.randomPropertyId);
        if (item)
            player->SendNewItem(item, li.count, false, false, true);
    }

    // Store quest items
    for (auto const& qi : loot.quest_items)
    {
        if (qi.is_looted)
            continue;

        ItemPosCountVec dest;
        player->CanStoreNewItem(NULL_BAG, NULL_SLOT, dest, qi.itemid, qi.count);

        Item* item = player->StoreNewItem(dest, qi.itemid, true, qi.randomPropertyId);
        if (item)
            player->SendNewItem(item, qi.count, false, false, true);
    }

    // Give gold if any
    if (loot.gold > 0)
    {
        player->ModifyMoney(loot.gold);
        player->UpdateAchievementCriteria(ACHIEVEMENT_CRITERIA_TYPE_LOOT_MONEY, loot.gold);
    }

    return true;
}

// ---------------------------------------------------------------------------
// Core: auto-gather a single mining/herb node
// ---------------------------------------------------------------------------

static bool AutoGatherNode(Player* player, GameObject* go)
{
    // Re-validate state (could have changed since search)
    if (!go->isSpawned() || go->getLootState() != GO_READY)
        return false;

    if (!go->IsInMap(player) || !go->InSamePhase(player))
        return false;

    SkillType skillId = SKILL_NONE;
    uint32 reqSkill = 0;
    if (!GetGatherInfo(go, player, skillId, reqSkill))
        return false;

    // Generate loot
    uint32 lootId = go->GetGOInfo()->GetLootId();
    if (!lootId)
    {
        go->SetLootState(GO_JUST_DEACTIVATED);
        return true;
    }

    Loot loot;
    loot.FillLoot(lootId, LootTemplates_Gameobject, player, true);

    if (!AutoStoreLoot(player, loot))
        return false; // Bags full — leave node intact

    // Skill-up (mirrors SpellEffects.cpp EffectOpenLock logic)
    if (skillId != SKILL_NONE)
    {
        uint32 pureSkillValue = player->GetPureSkillValue(skillId);
        if (pureSkillValue)
        {
            if (!go->IsInSkillupList(player->GetGUID()))
            {
                go->AddToSkillupList(player->GetGUID());
                player->UpdateGatherSkill(skillId, pureSkillValue, reqSkill);
            }
        }
    }

    // Despawn node (triggers normal respawn cycle)
    go->SetLootState(GO_JUST_DEACTIVATED);

    return true;
}

// ===========================================================================
//  CREATURE SKINNING
// ===========================================================================

// ---------------------------------------------------------------------------
// Skinnable creature check functor (for CreatureListSearcher)
// ---------------------------------------------------------------------------

class SkinnableCreatureInRange
{
public:
    SkinnableCreatureInRange(Player const* player, float range)
        : _player(player), _range(range) {}

    bool operator()(Creature* creature)
    {
        if (!creature || creature->IsAlive())
            return false;

        if (!_player->IsWithinDist(creature, _range, false))
            return false;

        // Must have UNIT_FLAG_SKINNABLE (set after regular loot is emptied)
        if (!creature->HasUnitFlag(UNIT_FLAG_SKINNABLE))
            return false;

        // Must have a skin loot ID
        CreatureTemplate const* cInfo = creature->GetCreatureTemplate();
        if (!cInfo || !cInfo->SkinLootId)
            return false;

        // Check that the player has the required skill type
        SkillType requiredSkill = cInfo->GetRequiredLootSkill();
        if (_player->GetSkillValue(requiredSkill) == 0)
            return false;

        // Skill level check: mirrors SpellEffects.cpp:4908 and Spell.cpp:6239
        int32 targetLevel = creature->GetLevel();
        int32 playerSkill = _player->GetSkillValue(requiredSkill);
        int32 reqValue = targetLevel < 10 ? 0 : targetLevel < 20 ? (targetLevel - 10) * 10 : targetLevel * 5;

        if (playerSkill < reqValue)
            return false;

        return true;
    }

private:
    Player const* _player;
    float _range;
};

// ---------------------------------------------------------------------------
// Core: auto-skin a single creature
// Mirrors EffectSkinning at SpellEffects.cpp:4889-4914
// ---------------------------------------------------------------------------

static bool AutoSkinCreature(Player* player, Creature* creature)
{
    // Re-validate
    if (creature->IsAlive() || !creature->HasUnitFlag(UNIT_FLAG_SKINNABLE))
        return false;

    if (!creature->IsInMap(player) || !creature->InSamePhase(player))
        return false;

    CreatureTemplate const* cInfo = creature->GetCreatureTemplate();
    if (!cInfo || !cInfo->SkinLootId)
        return false;

    SkillType skillId = cInfo->GetRequiredLootSkill();
    int32 targetLevel = creature->GetLevel();
    int32 reqValue = targetLevel < 10 ? 0 : targetLevel < 20 ? (targetLevel - 10) * 10 : targetLevel * 5;

    if (player->GetSkillValue(skillId) < reqValue)
        return false;

    // Regular loot must be fully emptied first (except critters)
    if (!creature->IsCritter() && !creature->loot.isLooted())
        return false;

    // Generate skinning loot
    Loot loot;
    loot.FillLoot(cInfo->SkinLootId, LootTemplates_Skinning, player, true);

    if (!AutoStoreLoot(player, loot))
        return false; // Bags full — leave corpse intact

    // Remove skinnable flag and mark as skinned (mirrors EffectSkinning)
    creature->RemoveUnitFlag(UNIT_FLAG_SKINNABLE);

    // Signal corpse system that skinning loot has been taken so the
    // decay timer starts (mirrors the DoLootRelease path after normal skinning).
    creature->loot.clear();
    creature->loot.loot_type = LOOT_SKINNING;
    creature->RemoveDynamicFlag(UNIT_DYNFLAG_LOOTABLE);
    creature->AllLootRemovedFromCorpse();

    // Skill-up with elite bonus (mirrors SpellEffects.cpp:4912-4913)
    int32 pureSkillValue = player->GetPureSkillValue(skillId);
    if (pureSkillValue > 0)
        player->UpdateGatherSkill(skillId, pureSkillValue, reqValue,
                                  creature->isElite() ? 2 : 1);

    return true;
}

// ===========================================================================
//  MINIMAP TRACKING
// ===========================================================================

// ---------------------------------------------------------------------------
// Resolve tracking bit values from spell DBC data
// ---------------------------------------------------------------------------

static void ResolveTrackingBits()
{
    // Find Herbs = spell 2383
    SpellInfo const* herbSpell = sSpellMgr->GetSpellInfo(2383);
    if (herbSpell)
        herbTrackBit = uint32(1) << (herbSpell->GetEffect(EFFECT_0).MiscValue - 1);

    // Find Minerals = spell 2580
    SpellInfo const* mineSpell = sSpellMgr->GetSpellInfo(2580);
    if (mineSpell)
        mineTrackBit = uint32(1) << (mineSpell->GetEffect(EFFECT_0).MiscValue - 1);

    // Find Fish = spell 43308 (fishing pools); DoScan keeps the bit on only for characters who know it and have Fishing
    SpellInfo const* fishSpell = sSpellMgr->GetSpellInfo(43308);
    if (fishSpell && fishSpell->GetEffect(EFFECT_0).MiscValue > 0)
        fishTrackBit = uint32(1) << (fishSpell->GetEffect(EFFECT_0).MiscValue - 1);

    LOG_INFO("module", "mod-auto-gather: Herb tracking bit = 0x{:08X}, Mine tracking bit = 0x{:08X}, Fish tracking bit = 0x{:08X}",
             herbTrackBit, mineTrackBit, fishTrackBit);
}

// ---------------------------------------------------------------------------
// Tofu: which kinds a character wants on its minimap
//
// Player setting mod-auto-gather index 0 holds a bit for every kind the character turned OFF, so a character with no row tracks everything it can.
// .nodetrack changes it, and casting a Find spell turns that kind on again. mod-tofu-character-services reads the same setting and runs the command for the Journal's Character Services page: change the source, index, bits, and command there too.
// ---------------------------------------------------------------------------

static std::string const TRACK_SETTING_SOURCE = "mod-auto-gather";
static constexpr uint32 TRACK_SETTING_OFF = 0;

struct TrackKind
{
    char const* name;   // as typed in .nodetrack
    char const* label;  // as shown in chat
    uint32 offBit;
    uint32 spellId;
    uint32 const& trackBit;
};

static constexpr uint32 SPELL_FIND_HERBS = 2383;
static constexpr uint32 SPELL_FIND_MINERALS = 2580;
static constexpr uint32 SPELL_FIND_FISH = 43308;

static TrackKind const TRACK_KINDS[] =
{
    { "herbs", "Herbs", 0x1, SPELL_FIND_HERBS, herbTrackBit },
    { "ore", "Ore", 0x2, SPELL_FIND_MINERALS, mineTrackBit },
    { "fish", "Fishing pools", 0x4, SPELL_FIND_FISH, fishTrackBit }
};

// Bots have no minimap and no choice of their own, so they get no settings row.
static uint32 TrackingOff(Player* player)
{
    return player->GetSession()->IsHeadless() ? 0 : player->GetPlayerSetting(TRACK_SETTING_SOURCE, TRACK_SETTING_OFF).value;
}

static bool CanTrack(Player* player, TrackKind const& kind)
{
    switch (kind.spellId)
    {
        case SPELL_FIND_HERBS:
            return player->GetSkillValue(SKILL_HERBALISM) > 0;
        case SPELL_FIND_MINERALS:
            return player->GetSkillValue(SKILL_MINING) > 0;
        default: // knows Find Fish (Weather-Beaten Journal) and has Fishing
            return player->HasSpell(SPELL_FIND_FISH) && player->GetSkillValue(SKILL_FISHING) > 0;
    }
}

// Puts the minimap in step with the character's skills and choices. Skinning has no tracking spell.
static void ApplyTracking(Player* player)
{
    uint32 const off = TrackingOff(player);
    for (TrackKind const& kind : TRACK_KINDS)
    {
        // Fishing pools: only when TrackFishing is on, so the stock Find Fish spell is untouched otherwise
        if (!kind.trackBit || (kind.spellId == SPELL_FIND_FISH && !cfgTrackFishing))
            continue;

        bool const wanted = !(off & kind.offBit) && CanTrack(player, kind);
        if (wanted == player->HasFlag(PLAYER_TRACK_RESOURCES, kind.trackBit))
            continue;

        if (wanted)
            player->SetFlag(PLAYER_TRACK_RESOURCES, kind.trackBit);
        else
            player->RemoveFlag(PLAYER_TRACK_RESOURCES, kind.trackBit);
    }
}

static void SetTracking(Player* player, TrackKind const& kind, bool on)
{
    uint32 const off = TrackingOff(player);
    player->UpdatePlayerSetting(TRACK_SETTING_SOURCE, TRACK_SETTING_OFF, on ? off & ~kind.offBit : off | kind.offBit);
    // The Find spell's own buff would stay lit, and come back at the next login, with nothing tracked.
    if (!on)
        player->RemoveAurasDueToSpell(kind.spellId);
}

// ===========================================================================
//  SCRIPTS
// ===========================================================================

class AutoGatherWorldScript : public WorldScript
{
public:
    AutoGatherWorldScript() : WorldScript("AutoGatherWorldScript",
        {WORLDHOOK_ON_AFTER_CONFIG_LOAD, WORLDHOOK_ON_STARTUP}) {}

    void OnAfterConfigLoad(bool reload) override
    {
        cfgEnable           = sConfigMgr->GetOption<bool>("AutoGather.Enable", true);
        cfgAnnounce         = sConfigMgr->GetOption<bool>("AutoGather.Announce", true);
        cfgAutoTrack        = sConfigMgr->GetOption<bool>("AutoGather.AutoTrack", true);
        cfgAutoLoot         = sConfigMgr->GetOption<bool>("AutoGather.AutoLoot", true);
        cfgLootRange        = sConfigMgr->GetOption<float>("AutoGather.LootRange", 10.0f);
        cfgScanIntervalMs   = sConfigMgr->GetOption<uint32>("AutoGather.ScanIntervalMs", 1000);
        cfgAllowInCombat    = sConfigMgr->GetOption<bool>("AutoGather.AllowInCombat", false);
        cfgAllowWhileMounted = sConfigMgr->GetOption<bool>("AutoGather.AllowWhileMounted", true);
        cfgTrackFishing     = sConfigMgr->GetOption<bool>("AutoGather.TrackFishing", false);

        if (reload)
            ResolveTrackingBits();
    }

    void OnStartup() override
    {
        ResolveTrackingBits();
    }
};

class AutoGatherPlayerScript : public PlayerScript
{
public:
    AutoGatherPlayerScript() : PlayerScript("AutoGatherPlayerScript",
        {PLAYERHOOK_ON_LOGIN, PLAYERHOOK_ON_UPDATE, PLAYERHOOK_ON_SPELL_CAST}) {}

    void OnPlayerLogin(Player* player) override
    {
        if (!cfgEnable)
            return;

        if (!cfgAnnounce)
            return;

        if (cfgAutoLoot)
            ChatHandler(player->GetSession()).PSendSysMessage("|cff00ff00[Auto-Gather]|r Module active. Gathering nodes and skinnable creatures will be auto-collected.");
        else if (cfgAutoTrack)
            ChatHandler(player->GetSession()).PSendSysMessage("|cff00ff00[Auto-Gather]|r Your minimap can track {} all at once. Pick which on the Journal's Services & Settings page (Character tab).", cfgTrackFishing ? "herbs, ore, and fishing pools" : "herbs and ore");
    }

    void OnPlayerUpdate(Player* player, uint32 p_time) override
    {
        if (!cfgEnable)
            return;

        auto* data = player->CustomData.GetDefault<AutoGatherPlayerData>("AutoGather");

        if (data->scanTimer < p_time)
        {
            data->scanTimer = cfgScanIntervalMs;
            DoScan(player);
        }
        else
            data->scanTimer -= p_time;
    }

    // Casting a Find spell turns its kind on again (Tofu).
    void OnPlayerSpellCast(Player* player, Spell* spell, bool /*skipCheck*/) override
    {
        if (!cfgEnable || !cfgAutoTrack || player->GetSession()->IsHeadless())
            return;

        for (TrackKind const& kind : TRACK_KINDS)
        {
            if (spell->GetSpellInfo()->Id != kind.spellId)
                continue;

            if (TrackingOff(player) & kind.offBit)
            {
                SetTracking(player, kind, true);
                ChatHandler(player->GetSession()).PSendSysMessage("{} on your minimap: on.", kind.label);
            }
            return;
        }
    }

private:
    static void DoScan(Player* player)
    {
        if (!player->IsAlive())
            return;

        if (!cfgAllowInCombat && player->IsInCombat())
            return;

        if (player->IsFlying() || player->IsInFlight())
            return;

        if (player->GetVehicle())
            return;

        if (player->IsNonMeleeSpellCast(false))
            return;

        if (player->HasUnitState(UNIT_STATE_STUNNED | UNIT_STATE_CONFUSED | UNIT_STATE_FLEEING))
            return;

        bool hasHerbalism = player->GetSkillValue(SKILL_HERBALISM) > 0;
        bool hasMining    = player->GetSkillValue(SKILL_MINING)    > 0;
        bool hasSkinning  = player->GetSkillValue(SKILL_SKINNING)  > 0;

        // --- Minimap tracking ---
        if (cfgAutoTrack)
            ApplyTracking(player);

        if (!hasHerbalism && !hasMining && !hasSkinning)
            return;

        if (!cfgAutoLoot)
            return;

        if (!cfgAllowWhileMounted && player->IsMounted())
            return;

        float range = cfgLootRange;

        // --- Auto-gather mining/herb nodes ---
        if (hasHerbalism || hasMining)
        {
            std::list<GameObject*> nodes;
            GatherableNodeInRange goCheck(player, range);
            Acore::GameObjectListSearcher<GatherableNodeInRange> goSearcher(player, nodes, goCheck);
            Cell::VisitObjects(player, goSearcher, range);

            for (GameObject* go : nodes)
            {
                if (AutoGatherNode(player, go))
                    break; // One node per scan cycle
            }
        }

        // --- Auto-skin dead creatures ---
        // Some creatures require Herbalism or Mining to skin
        // (CREATURE_TYPE_FLAG_SKIN_WITH_HERBALISM / SKIN_WITH_MINING),
        // so we scan whenever the player has any gathering skill.
        // The functor checks the specific required skill per-creature.
        if (hasSkinning || hasHerbalism || hasMining)
        {
            std::list<Creature*> corpses;
            SkinnableCreatureInRange crCheck(player, range);
            Acore::CreatureListSearcher<SkinnableCreatureInRange> crSearcher(player, corpses, crCheck);
            Cell::VisitObjects(player, crSearcher, range);

            for (Creature* creature : corpses)
            {
                if (AutoSkinCreature(player, creature))
                    break; // One skin per scan cycle
            }
        }
    }
};

// .nodetrack [<herbs, ore, fish, or all> <on or off>] (Tofu); without arguments it shows what is on.
class AutoGatherCommandScript : public CommandScript
{
public:
    AutoGatherCommandScript() : CommandScript("AutoGatherCommandScript") {}

    Acore::ChatCommands::ChatCommandTable GetCommands() const override
    {
        static Acore::ChatCommands::ChatCommandTable commandTable =
        {
            { "nodetrack", HandleNodeTrackCommand, SEC_PLAYER, Acore::ChatCommands::Console::No }
        };
        return commandTable;
    }

    static bool HandleNodeTrackCommand(ChatHandler* handler, Optional<std::string> what, Optional<std::string> state)
    {
        Player* player = handler->GetPlayer();
        if (!player)
            return false;

        if (!cfgEnable || !cfgAutoTrack)
        {
            handler->SendSysMessage("Node tracking is turned off on this server.");
            return true;
        }

        if (what)
        {
            bool const all = *what == "all";
            bool known = all;
            for (TrackKind const& kind : TRACK_KINDS)
                known = known || *what == kind.name;

            if (!known || !state || (*state != "on" && *state != "off"))
            {
                handler->SendSysMessage("Type .nodetrack herbs, ore, fish, or all, then on or off.");
                return true;
            }

            for (TrackKind const& kind : TRACK_KINDS)
                if (all || *what == kind.name)
                    SetTracking(player, kind, *state == "on");
            ApplyTracking(player);
        }

        uint32 const off = TrackingOff(player);
        std::string text;
        for (TrackKind const& kind : TRACK_KINDS)
            text += (text.empty() ? "" : ", ") + std::string(kind.label) + ((off & kind.offBit) ? " off" : " on");
        handler->SendSysMessage("On your minimap: " + text + ".");
        return true;
    }
};

// ---------------------------------------------------------------------------
// Entry point
// ---------------------------------------------------------------------------

void AddSC_auto_gather()
{
    new AutoGatherWorldScript();
    new AutoGatherPlayerScript();
    new AutoGatherCommandScript();
}

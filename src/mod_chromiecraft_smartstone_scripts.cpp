/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license: https://github.com/azerothcore/azerothcore-wotlk/blob/master/LICENSE-AGPL3
 */

#include "BattlefieldMgr.h"
#include "Chat.h"
#include "CombatAI.h"
#include "GameTime.h"
#include "ObjectMgr.h"
#include "PlayerSettings.h"
#include "ScriptMgr.h"
#include "Smartstone.h"
#include "Pet.h"
#include "Player.h"
#include "Mail.h"
#include "Vehicle.h"

#include <algorithm>
#include <cstring>

namespace
{
    // mod-weekend-xp setting namespace and slot indices. The module stores
    // its rate as a `float` reinterpreted as `uint32` because PlayerSetting
    // values are uint32; we mirror that encoding so its reader sees the
    // intended float.
    constexpr char const* WEEKEND_XP_SETTING_NS      = "mod-double-xp-weekend";
    constexpr uint32      WEEKEND_XP_SETTING_RATE    = 0;
    // Slot 1: per-player bonus opt-out. When set to 1, mod-weekend-xp's
    // GetExperienceRate short-circuits to 1.0f regardless of the rate slot
    // or server-config xpAmount.
    constexpr uint32      WEEKEND_XP_SETTING_DISABLE = 1;
    // Slot 3: per-player Joyous Journeys opt-out. 0 = receiving bonus (default), 1 = opted out.
    constexpr uint32      WEEKEND_XP_SETTING_JJ      = 3;

    // Shown in place of the DB-loaded service title for SERVICE_XP_RATE_DISABLED when the player already
    // has PLAYER_FLAGS_NO_XP_GAIN set, so the same button doubles as a re-enable toggle.
    constexpr char const* XP_RATE_ENABLE_BUTTON_TEXT =
        "|TInterface/icons/Spell_Holy_BorrowedTime:30:30:-18:0|t Enable experience gains";

    // Same toggle pattern for the Joyous Journeys button: DB row text is the "disable" variant (default
    // player state has the bonus active), and we swap to this when the player has opted out.
    constexpr char const* JOYOUS_JOURNEYS_ENABLE_BUTTON_TEXT =
        "|TInterface/icons/INV_Misc_PocketWatch_01:30:30:-18:0|t Enable Joyous Journeys";

    // Mirrors mod-resurrection-scroll/src/ResurrectionScroll.h to avoid a build-time dependency.
    constexpr char const* MOD_ROS_STRING_NS              = "mod_ros";
    constexpr uint32      MOD_ROS_SETTING_DISABLE        = 0;
    constexpr uint32      MOD_ROS_LANG_BONUS_ENABLED     = 2;
    constexpr uint32      MOD_ROS_LANG_BONUS_DISABLED    = 3;
    constexpr uint32      MOD_ROS_LANG_DISCLAIMER_RESTED = 4;
    constexpr uint32      MOD_ROS_LANG_DISCLAIMER_NO_REM = 5;

    constexpr char const* RES_SCROLL_ENABLE_BUTTON_TEXT =
        "|TInterface/icons/Spell_ChargePositive:30:30:-18:0|t Enable bonus";

    uint32 EncodeWeekendXpRate(float rate)
    {
        uint32 encoded = 0;
        std::memcpy(&encoded, &rate, sizeof(encoded));
        return encoded;
    }

    float DecodeWeekendXpRate(uint32 encoded)
    {
        float rate = 0.0f;
        std::memcpy(&rate, &encoded, sizeof(rate));
        return rate;
    }

    // Cached to avoid rebuilding the namespace string in the patch hot path.
    std::string const CostumeMiscNamespace = ModName + "#misc";

    // mod-transmog's per-player setting (Transmogrification.h): slot 0,
    // value 1 = hide other players' transmog (see real gear), 0 = show.
    constexpr char const* TRANSMOG_SETTING_NS   = "mod-transmog";
    constexpr uint32      TRANSMOG_SETTING_HIDE = 0;

    // One announcer toggle: the core flag it reads for the current state, the
    // menu-item wording, and the `.settings announcer <type>` keyword used to
    // flip it (the command owns the write and its own confirmation message).
    struct AnnouncerToggle
    {
        uint32      action;
        uint32      flag;
        char const* menuText;
        char const* commandType;
    };

    constexpr AnnouncerToggle ANNOUNCER_TOGGLES[] =
    {
        { SMARTSTONE_ACTION_TOGGLE_ANNOUNCE_BG,            ANNOUNCER_FLAG_DISABLE_BG_QUEUE,      "battleground queue", "bg" },
        { SMARTSTONE_ACTION_TOGGLE_ANNOUNCE_ARENA,         ANNOUNCER_FLAG_DISABLE_ARENA_QUEUE,   "arena queue",        "arena" },
        { SMARTSTONE_ACTION_TOGGLE_ANNOUNCE_PVP_START,     ANNOUNCER_FLAG_DISABLE_PVP_START,     "PvP start",          "pvpstart" },
        { SMARTSTONE_ACTION_TOGGLE_ANNOUNCE_AUTOBROADCAST, ANNOUNCER_FLAG_DISABLE_AUTOBROADCAST, "broadcasts",         "autobroadcast" },
    };

    AnnouncerToggle const* FindAnnouncerToggle(uint32 action)
    {
        for (auto const& toggle : ANNOUNCER_TOGGLES)
            if (toggle.action == action)
                return &toggle;
        return nullptr;
    }
}

enum GameObjectEntry
{
    GO_BARBERSHOP_CHAIR = 191029,
};

enum CreatureEntries
{
    NPC_BARBER = 80000
};

enum Spells
{
    SPELL_FLYING_MACHINE = 44153
};

enum Texts
{
    SAY_BARBER_SPAWN           = 0,
    SAY_BARBER_DESPAWN         = 1
};

class item_chromiecraft_smartstone : public ItemScript
{
public:

    item_chromiecraft_smartstone() : ItemScript("item_chromiecraft_smartstone") { }

    void OnGossipSelect(Player* player, Item* item, uint32  /*sender*/, uint32 action) override
    {
        sSmartstone->ProcessExpiredServices(player);

        uint8 subscriptionLevel = GetPlayerSubscriptionLevel(player);

        auto pets = sSmartstone->Pets;
        auto costumes = sSmartstone->Costumes;

        const auto actionKey = sSmartstone->DecodeActionId(action);
        if (!actionKey.has_value())
        {
            ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_INVALID_ACTION);
            return;
        }
        const auto actionId = actionKey->actionId;
        const auto actionType = actionKey->type;

        /**
         * @todo: refactor in multiple functions
         *
         */
        switch (actionType)
        {
            case ACTION_TYPE_CATEGORY:
            {
                // Save current state before navigating to new category
                PushMenuState(player);
                // Show items in the selected category
                ShowCategoryItems(actionId, player, item, subscriptionLevel);
                return;
            }
            case ACTION_TYPE_UTIL:
            {
                switch (actionId)
                {
                    case SMARTSTONE_ACTION_BACK:
                    {
                        auto _menuHistory = sSmartstone->MenuStateHolder[player->GetGUID()];
                        if (!_menuHistory.empty())
                        {
                            SmartstoneMenuState previousState = _menuHistory.back();
                            _menuHistory.pop_back();

                            // Restore previous state
                            _currentMenuState[player->GetGUID()].lastCategory = previousState.lastCategory;
                            _currentMenuState[player->GetGUID()].currentPage = previousState.currentPage;

                            // Show the previous category (don't clear the restored state!)
                            auto const& _menuState = _currentMenuState[player->GetGUID()];
                            ShowCategoryItems(_menuState.lastCategory, player, item, subscriptionLevel, _menuState.currentPage);
                        }
                        else
                        {
                            // No history, go to main menu
                            ClearLastCategory(player);
                            ShowMainMenu(player, item, subscriptionLevel);
                        }
                        return;
                    }
                    case SMARTSTONE_ACTION_NEXT_PAGE:
                    case SMARTSTONE_ACTION_LAST_PAGE:
                    {
                        actionId == SMARTSTONE_ACTION_LAST_PAGE ? PreviousPage(player) : NextPage(player);
                        auto const& _menuState = _currentMenuState[player->GetGUID()];
                        ShowCategoryItems(_menuState.lastCategory, player, item, subscriptionLevel, _menuState.currentPage);
                        return;
                    }
                    case SMARTSTONE_ACTION_UNSUMMON_COMPANION:
                    {
                        if ((!sSmartstone->IsSmartstoneCanUseInBG() && player->InBattleground()) ||
                            (!sSmartstone->IsSmartstoneCanUseInArena() && player->InArena()))
                        {
                            ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_NO_BG_ARENA);
                            break;
                        }

                        if (!sSmartstone->IsSmartstoneCanUseInCombat() && player->IsInCombat()) {
                            ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_NO_COMBAT);
                            break;
                        }

                        if (!sSmartstone->IsSmartstoneCanUseInPvP() && player->IsInCombat() && player->IsPvP())
                        {
                            ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_NO_PVP);
                            break;
                        }

                        if (Creature* cr = player->GetCompanionPet())
                            cr->DespawnOrUnsummon();
                        break;
                    }
                    case SMARTSTONE_ACTION_UNSUMMON_PET:
                    {
                        if ((!sSmartstone->IsSmartstoneCanUseInBG() && player->InBattleground()) ||
                            (!sSmartstone->IsSmartstoneCanUseInArena() && player->InArena()))
                        {
                            ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_NO_BG_ARENA);
                            break;
                        }

                        if (!sSmartstone->IsSmartstoneCanUseInCombat() && player->IsInCombat()) {
                            ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_NO_COMBAT);
                            break;
                        }

                        if (!sSmartstone->IsSmartstoneCanUseInPvP() && player->IsInCombat() && player->IsPvP())
                        {
                            ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_NO_PVP);
                            break;
                        }

                        if (Guardian* cr = player->GetGuardianPet())
                            cr->DespawnOrUnsummon();
                        break;
                    }
                    case SMARTSTONE_ACTION_REMOVE_COSTUME:
                    {
                        if (sSmartstone->GetCurrentCostume(player))
                        {
                            player->DeMorph();
                            sSmartstone->SetCurrentCostume(player, 0);
                        }
                        break;
                    }
                    case SMARTSTONE_ACTION_TOGGLE_HIDE_COSTUMES:
                    {
                        bool const nowHidden = !sSmartstone->IsHidingCostumes(player);
                        sSmartstone->SetHideCostumes(player, nowHidden);
                        sSmartstone->RefreshSmartstoneVisibilityFor(player);
                        ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName,
                            nowHidden ? LANG_MOD_COSTUMES_NOW_HIDDEN : LANG_MOD_COSTUMES_NOW_SHOWN);
                        ShowCategoryItems(CATEGORY_DISPLAY_OPTIONS, player, item, subscriptionLevel);
                        return;
                    }
                    case SMARTSTONE_ACTION_TOGGLE_HIDE_FORMS:
                    {
                        bool const nowHidden = !sSmartstone->IsHidingForms(player);
                        sSmartstone->SetHideForms(player, nowHidden);
                        sSmartstone->RefreshSmartstoneVisibilityFor(player);
                        ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName,
                            nowHidden ? LANG_MOD_FORMS_NOW_HIDDEN : LANG_MOD_FORMS_NOW_SHOWN);
                        ShowCategoryItems(CATEGORY_DISPLAY_OPTIONS, player, item, subscriptionLevel);
                        return;
                    }
                    case SMARTSTONE_ACTION_TOGGLE_HIDE_MINIONS:
                    {
                        bool const nowHidden = !sSmartstone->IsHidingMinions(player);
                        sSmartstone->SetHideMinions(player, nowHidden);
                        sSmartstone->RefreshSmartstoneVisibilityFor(player);
                        ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName,
                            nowHidden ? LANG_MOD_MINIONS_NOW_HIDDEN : LANG_MOD_MINIONS_NOW_SHOWN);
                        ShowCategoryItems(CATEGORY_DISPLAY_OPTIONS, player, item, subscriptionLevel);
                        return;
                    }
                    case SMARTSTONE_ACTION_TOGGLE_TRANSMOG:
                    {
                        if (!sSmartstone->IsTransmogToggleEnabled())
                            break;

                        // Reuse mod-transmog's own command (flip + visibility
                        // refresh + ack). Setting 1 = visuals currently off, so
                        // toggle them on; otherwise off.
                        bool const currentlyHidden = player->GetPlayerSetting(TRANSMOG_SETTING_NS, TRANSMOG_SETTING_HIDE).value != 0;
                        ChatHandler(player->GetSession()).ParseCommands(currentlyHidden ? ".transmog on" : ".transmog off");
                        ShowCategoryItems(CATEGORY_DISPLAY_OPTIONS, player, item, subscriptionLevel);
                        return;
                    }
                    case SMARTSTONE_ACTION_TOGGLE_ANNOUNCE_BG:
                    case SMARTSTONE_ACTION_TOGGLE_ANNOUNCE_ARENA:
                    case SMARTSTONE_ACTION_TOGGLE_ANNOUNCE_PVP_START:
                    case SMARTSTONE_ACTION_TOGGLE_ANNOUNCE_AUTOBROADCAST:
                    {
                        if (!sSmartstone->IsQueueAnnouncerEnabled())
                            break;

                        AnnouncerToggle const* toggle = FindAnnouncerToggle(actionId);
                        if (!toggle)
                            break;

                        // Reuse the core `.settings announcer` command (flip + its own
                        // confirmation), mirroring the transmog toggle above. Announcer
                        // flag set == that type is currently disabled, so a disabled type
                        // is turned on and vice versa.
                        bool const currentlyDisabled = player->GetPlayerSetting(AzerothcorePSSource, SETTING_ANNOUNCER_FLAGS).HasFlag(toggle->flag);
                        ChatHandler(player->GetSession()).ParseCommands(
                            Acore::StringFormat(".settings announcer {} {}", toggle->commandType, currentlyDisabled ? "on" : "off"));
                        ShowCategoryItems(CATEGORY_ANNOUNCEMENTS, player, item, subscriptionLevel);
                        return;
                    }
                    case SMARTSTONE_ACTION_REMOVE_AURA:
                    {
                        sSmartstone->removeCurrentAura(player);
                        break;
                    }
                    case SMARTSTONE_ACTION_RESET_BEAR_FORM:
                    {
                        sSmartstone->SetDruidFormDisplay(player, DRUID_FORM_BEAR, 0);
                        sSmartstone->RestoreDefaultFormDisplay(player, DRUID_FORM_BEAR);
                        break;
                    }
                    case SMARTSTONE_ACTION_RESET_CAT_FORM:
                    {
                        sSmartstone->SetDruidFormDisplay(player, DRUID_FORM_CAT, 0);
                        sSmartstone->RestoreDefaultFormDisplay(player, DRUID_FORM_CAT);
                        break;
                    }
                    case SMARTSTONE_ACTION_RESET_TRAVEL_FORM:
                    {
                        sSmartstone->SetDruidFormDisplay(player, DRUID_FORM_TRAVEL, 0);
                        sSmartstone->RestoreDefaultFormDisplay(player, DRUID_FORM_TRAVEL);
                        break;
                    }
                    case SMARTSTONE_ACTION_RESET_FLIGHT_FORM:
                    {
                        sSmartstone->SetDruidFormDisplay(player, DRUID_FORM_FLIGHT, 0);
                        sSmartstone->RestoreDefaultFormDisplay(player, DRUID_FORM_FLIGHT);
                        break;
                    }
                    case SMARTSTONE_ACTION_RESET_AQUATIC_FORM:
                    {
                        sSmartstone->SetDruidFormDisplay(player, DRUID_FORM_AQUATIC, 0);
                        sSmartstone->RestoreDefaultFormDisplay(player, DRUID_FORM_AQUATIC);
                        break;
                    }
                    case SMARTSTONE_ACTION_RESET_TREE_FORM:
                    {
                        sSmartstone->SetDruidFormDisplay(player, DRUID_FORM_TREE, 0);
                        sSmartstone->RestoreDefaultFormDisplay(player, DRUID_FORM_TREE);
                        break;
                    }
                    case SMARTSTONE_ACTION_RESET_MOONKIN_FORM:
                    {
                        sSmartstone->SetDruidFormDisplay(player, DRUID_FORM_MOONKIN, 0);
                        sSmartstone->RestoreDefaultFormDisplay(player, DRUID_FORM_MOONKIN);
                        break;
                    }
                    case SMARTSTONE_ACTION_RESET_GHOST_WOLF_FORM:
                    {
                        sSmartstone->SetShamanFormDisplay(player, SHAMAN_FORM_GHOST_WOLF, 0);
                        sSmartstone->RestoreDefaultShamanFormDisplay(player, SHAMAN_FORM_GHOST_WOLF);
                        break;
                    }
                    case SMARTSTONE_ACTION_RESET_FERAL_SPIRITS:
                    {
                        sSmartstone->SetShamanGuardianDisplay(player, SHAMAN_GUARDIAN_FERAL_SPIRIT, 0);
                        sSmartstone->RefreshControlledMinionPerkDisplays(player);
                        break;
                    }
                    case SMARTSTONE_ACTION_RESET_GHOUL:
                    {
                        sSmartstone->SetDeathKnightGuardianDisplay(player, DK_GUARDIAN_GHOUL, 0);
                        sSmartstone->RefreshControlledMinionPerkDisplays(player);
                        break;
                    }
                    case SMARTSTONE_ACTION_RESET_ARMY_OF_THE_DEAD:
                    {
                        sSmartstone->SetDeathKnightGuardianDisplay(player, DK_GUARDIAN_ARMY_OF_THE_DEAD, 0);
                        sSmartstone->RefreshControlledMinionPerkDisplays(player);
                        break;
                    }
                    case SMARTSTONE_ACTION_RESET_POLYMORPH:
                    {
                        // Targets already polymorphed keep the skin until Polymorph ends.
                        sSmartstone->SetMageSpellDisplay(player, MAGE_SPELL_POLYMORPH, 0);
                        sSmartstone->SetMageSpellDisplay(player, MAGE_SPELL_WILD_POLYMORPH, 0);
                        break;
                    }
                    case SMARTSTONE_ACTION_RESET_WATER_ELEMENTAL:
                    {
                        sSmartstone->SetMageGuardianDisplay(player, MAGE_GUARDIAN_WATER_ELEMENTAL, 0);
                        sSmartstone->RefreshControlledMinionPerkDisplays(player);
                        break;
                    }
                    case SMARTSTONE_ACTION_RESET_SPIRIT_OF_REDEMPTION:
                    {
                        sSmartstone->SetPriestFormDisplay(player, PRIEST_FORM_SPIRIT_OF_REDEMPTION, 0);
                        // Spirit of Redemption only lasts ~15s after death
                        // and ends with the priest's revive — no live revert.
                        break;
                    }
                    case SMARTSTONE_ACTION_RESET_SHADOWFORM:
                    {
                        sSmartstone->SetPriestFormDisplay(player, PRIEST_FORM_SHADOW, 0);
                        break;
                    }
                    case SMARTSTONE_ACTION_RESET_WARLOCK_PET_IMP:
                    case SMARTSTONE_ACTION_RESET_WARLOCK_PET_VOIDWALKER:
                    case SMARTSTONE_ACTION_RESET_WARLOCK_PET_FELHUNTER:
                    case SMARTSTONE_ACTION_RESET_WARLOCK_PET_SUCCUBUS:
                    case SMARTSTONE_ACTION_RESET_WARLOCK_PET_FELGUARD:
                    case SMARTSTONE_ACTION_RESET_WARLOCK_PET_DOOMGUARD:
                    {
                        // Slot derived positionally — the action enum is laid
                        // out to match WarlockPetSlot starting at IMP.
                        uint8 slot = actionId - SMARTSTONE_ACTION_RESET_WARLOCK_PET_IMP;
                        sSmartstone->SetWarlockPetDisplay(player, slot, 0);
                        sSmartstone->RefreshControlledMinionPerkDisplays(player);
                        break;
                    }
                }
                break;
            }
            case ACTION_TYPE_SERVICE:
            {
                // Defence-in-depth: the menu builder already hides XP-rate
                // services for challenge characters, but block direct gossip
                // action ids too so a crafted client can't bypass it.
                if (Smartstone::IsChallengeCharacter(player)
                    && (actionId == SERVICE_XP_RATE_2X
                     || actionId == SERVICE_XP_RATE_1X
                     || actionId == SERVICE_XP_RATE_DISABLED
                     || actionId == SERVICE_JOYOUS_JOURNEYS))
                {
                    ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_INVALID_ACTION);
                    break;
                }

                switch (actionId)
                {
                    case SERVICE_BARBERSHOP:
                    {
                        if (sSmartstone->GetBarberDuration() == Seconds::zero())
                        {
                            ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_BARBER_UNAVAILABLE);
                            break;
                        }

                        if (!sSmartstone->CanUseSmartstone(player))
                        {
                            ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_NO_INSTANCE_BG);
                            break;
                        }

                        if (player->FindNearestCreature(NPC_BARBER, 100.0f))
                        {
                            ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_BARBER_ALREADY_SUMMONED);
                            break;
                        }

                        if (Creature* barber = player->SummonCreature(NPC_BARBER, player->GetNearPosition(2.0f, 0.0f), TEMPSUMMON_MANUAL_DESPAWN))
                        {
                            barber->AI()->Talk(SAY_BARBER_SPAWN);
                            barber->SummonGameObject(GO_BARBERSHOP_CHAIR, player->GetPositionX(), player->GetPositionY(), player->GetPositionZ(), 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 2000);
                            barber->SetFacingToObject(player);

                            barber->m_Events.AddEventAtOffset([barber] {
                                barber->AddAura(SPELL_FLYING_MACHINE, barber);
                                barber->AI()->Talk(SAY_BARBER_DESPAWN);
                                Position pos = barber->GetNearPosition(20.0f, 0.0f);
                                barber->GetMotionMaster()->MovePoint(0, pos);
                                barber->DespawnOrUnsummon(4s);
                            }, sSmartstone->GetBarberDuration());
                        }
                        break;
                    }
                    case SERVICE_XP_RATE_2X:
                    {
                        player->RemovePlayerFlag(PLAYER_FLAGS_NO_XP_GAIN);
                        player->UpdatePlayerSetting(WEEKEND_XP_SETTING_NS,
                            WEEKEND_XP_SETTING_RATE, EncodeWeekendXpRate(2.0f));
                        ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_XP_RATE_2X);
                        break;
                    }
                    case SERVICE_XP_RATE_1X:
                    {
                        player->RemovePlayerFlag(PLAYER_FLAGS_NO_XP_GAIN);
                        player->UpdatePlayerSetting(WEEKEND_XP_SETTING_NS,
                            WEEKEND_XP_SETTING_RATE, EncodeWeekendXpRate(1.0f));
                        ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_XP_RATE_1X);
                        break;
                    }
                    case SERVICE_XP_RATE_DISABLED:
                    {
                        // Single service id 4 toggles XP off/on. The button text shown by the menu builder
                        // mirrors this state.
                        if (player->HasPlayerFlag(PLAYER_FLAGS_NO_XP_GAIN))
                        {
                            // Re-enable. Allowed anywhere (no BG/arena gate on enabling — gating only
                            // restricts disabling).
                            player->RemovePlayerFlag(PLAYER_FLAGS_NO_XP_GAIN);
                            ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_XP_RATE_ENABLED);
                            break;
                        }

                        if (player->InBattleground() || player->InArena())
                        {
                            ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_NO_BG_ARENA);
                            break;
                        }

                        // Core check: Player::GiveXP short-circuits when this flag is set, regardless of XP
                        // source. Same mechanism used by the Behsten/Slahtz NPCs in capital cities.
                        player->SetPlayerFlag(PLAYER_FLAGS_NO_XP_GAIN);
                        ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_XP_RATE_DISABLED);
                        break;
                    }
                    case SERVICE_JOYOUS_JOURNEYS:
                    {
                        // The slot is an opt-out flag: 0 = receiving bonus, 1 = opted out. Toggle it,
                        // then ack with the matching message. Visibility gating (event-active check)
                        // happens in the menu builder, so we don't repeat it here.
                        uint32 current = player->GetPlayerSetting(WEEKEND_XP_SETTING_NS, WEEKEND_XP_SETTING_JJ).value;
                        uint32 toggled = (current == 0) ? 1u : 0u;
                        player->UpdatePlayerSetting(WEEKEND_XP_SETTING_NS, WEEKEND_XP_SETTING_JJ, toggled);
                        uint32 ackId = toggled ? LANG_MOD_JOYOUS_JOURNEYS_DISABLED : LANG_MOD_JOYOUS_JOURNEYS_ENABLED;
                        ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, ackId);
                        break;
                    }
                    case SERVICE_RES_SCROLL_BONUS:
                    {
                        // Slot 0 = receiving bonus (default), 1 = opted out. Acks reuse mod_ros's
                        // own strings for parity with the .rscroll disable command.
                        uint32 current = player->GetPlayerSetting(MOD_ROS_STRING_NS, MOD_ROS_SETTING_DISABLE).value;
                        uint32 toggled = (current == 0) ? 1u : 0u;
                        player->UpdatePlayerSetting(MOD_ROS_STRING_NS, MOD_ROS_SETTING_DISABLE, toggled);

                        ChatHandler ch(player->GetSession());
                        if (toggled == 0)
                            ch.PSendModuleSysMessage(MOD_ROS_STRING_NS, MOD_ROS_LANG_BONUS_ENABLED);
                        else
                        {
                            ch.PSendModuleSysMessage(MOD_ROS_STRING_NS, MOD_ROS_LANG_BONUS_DISABLED);
                            ch.PSendModuleSysMessage(MOD_ROS_STRING_NS, MOD_ROS_LANG_DISCLAIMER_RESTED);
                            ch.PSendModuleSysMessage(MOD_ROS_STRING_NS, MOD_ROS_LANG_DISCLAIMER_NO_REM);
                        }
                        break;
                    }
                    case SERVICE_RES_SCROLL_INFO:
                    {
                        // Replicate `.rscroll info` for the calling player. Going through ParseCommands
                        // avoids duplicating the eligibility/expiration logic and means any future
                        // change to mod-ros's info output is picked up automatically.
                        ChatHandler(player->GetSession()).ParseCommands(".rscroll info");
                        break;
                    }
                }
                break;
            }
            case ACTION_TYPE_PET:
            {
                if (!sSmartstone->CanUseSmartstone(player))
                {
                    ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_NO_INSTANCE_BG);
                    break;
                }

                if (sSmartstone->IsBattlefieldUseBlocked(player))
                {
                    ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_NO_PVP);
                    break;
                }

                player->CastCustomSpell(90001, SPELLVALUE_MISCVALUE0, actionId);
                break;
            }
            case ACTION_TYPE_COMPANION:
            {
                player->CastCustomSpell(90000, SPELLVALUE_MISCVALUE0, actionId);
                break;
            }
            case ACTION_TYPE_COSTUME:
            {

                if ((!sSmartstone->IsSmartstoneCanUseInBG() && player->InBattleground()) ||
                    (!sSmartstone->IsSmartstoneCanUseInArena() && player->InArena()))
                    {
                    ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_NO_BG_ARENA);
                    break;
                }

                if (!sSmartstone->IsSmartstoneCanUseInCombat() && player->IsInCombat()) {
                    ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_NO_COMBAT);
                    break;
                }

                if ((!sSmartstone->IsSmartstoneCanUseInPvP() && player->IsInCombat() && player->IsPvP())
                    || sSmartstone->IsBattlefieldUseBlocked(player)) {
                    ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_NO_PVP);
                    break;
                }

                if (sSmartstone->HasCostumeCooldown(player, actionId) && !player->GetCommandStatus(CHEAT_COOLDOWN))
                {
                    uint32 remaining = sSmartstone->GetCostumeCooldownRemaining(player, actionId);
                    uint32 minutes = remaining / 60;
                    uint32 seconds = remaining % 60;
                    ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_COSTUME_COOLDOWN_MINS, minutes, seconds);
                    break;
                }

                sSmartstone->ApplyCostume(player, actionId);

                break;
            }
            case ACTION_TYPE_AURA:
            {
                SmartstoneAuraData aura = sSmartstone->GetAuraData(actionId);
                if (player->HasAura(aura.SpellID))
                {
                    ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_AURA_ALREADY_ACTIVE);
                    break;
                }

                sSmartstone->removeCurrentAura(player);

                sSmartstone->SetCurrentAura(player, aura.SpellID);
                player->AddAura(aura.SpellID, player);
                ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_AURA_NOW_ACTIVE, aura.Description);
                break;
            }
            case ACTION_TYPE_VEHICLE:
            {
                if (!sSmartstone->CanUseSmartstone(player))
                {
                    ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_NO_INSTANCE_BG);
                    break;
                }

                if (player->IsInCombat())
                {
                    ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_NO_VEHICLE_COMBAT);
                    break;
                }

                SmartstoneVehicleData vehicleData = sSmartstone->GetVehicleData(actionId);

                if (vehicleData.HasFlag(SMARTSTONE_VEHICLE_FLAG_FLY))
                {
                    if (player->GetSkillValue(SKILL_RIDING) < 225)
                    {
                        ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_NEED_RIDING_SKILL);
                        break;
                    }

                    uint32 mapId = player->GetMapId();
                    Battlefield* Bf = sBattlefieldMgr->GetBattlefieldToZoneId(player->GetZoneId());
                    if (AreaTableEntry const* pArea = sAreaTableStore.LookupEntry(player->GetAreaId()))
                        if ((pArea->flags & AREA_FLAG_NO_FLY_ZONE) || (Bf && !Bf->CanFlyIn()) ||
                            (mapId == MAP_KALIMDOR || mapId == MAP_EASTERN_KINGDOMS))
                        {
                            ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_NO_FLY_HERE);
                            break;
                        }
                }

                Creature* creature = player->SummonCreature(vehicleData.CreatureId, *player, TEMPSUMMON_MANUAL_DESPAWN);

                if (!creature)
                    break;

                if (!vehicleData.HasFlag(SMARTSTONE_VEHICLE_FLAG_FOLLOW))
                {
                    ObjectGuid vehicleGuid = creature->GetGUID();
                    player->m_Events.AddEventAtOffset([player, vehicleGuid] {
                        if (Creature* vehicle = ObjectAccessor::GetCreature(*player, vehicleGuid))
                        {
                            player->CastCustomSpell(60683, SPELLVALUE_BASE_POINT0, 1, vehicle, true);
                            if (vehicle->CanFly())
                            {
                                vehicle->GetMotionMaster()->MoveTakeoff(0, *player);
                                vehicle->SetDisableGravity(true);
                                vehicle->SetCanFly(true);
                                player->RemoveUnitFlag(UNIT_FLAG_NOT_SELECTABLE);
                            }
                        }
                    }, 500ms);
                }
                else
                {
                    creature->GetMotionMaster()->MoveFollow(player, PET_FOLLOW_DIST, PET_FOLLOW_ANGLE);
                }

                break;
            }
            case ACTION_TYPE_MOUNT:
            {
                if (!sSmartstone->CanUseSmartstone(player))
                {
                    ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_NO_INSTANCE_BG);
                    break;
                }

                SmartstoneMountData mount = sSmartstone->GetMountData(actionId);

                if (!player->GetAuraEffectsByType(SPELL_AURA_MOUNTED).empty())
                    player->SetUInt32Value(UNIT_FIELD_MOUNTDISPLAYID, mount.ModelID);
                else
                    ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_MUST_BE_MOUNTED);

                break;
            }
            case ACTION_TYPE_PERK:
            {
                SmartstonePerkData perk = sSmartstone->GetPerkData(actionId);
                if (!perk.Id)
                {
                    ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_INVALID_ACTION);
                    break;
                }

                // Gate by unlock (account-setting) unless GM/debug.
                if (!sSmartstone->IsPerkUnlocked(player, perk.Id))
                {
                    ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_NO_ACCESS, perk.Title);
                    break;
                }

                // Route on Effect. Add new SmartstonePerkEffect entries here as perks grow.
                bool handled = true;
                switch (perk.Effect)
                {
                    case PERK_EFFECT_DRUID_FORM_BEAR:
                        sSmartstone->SetDruidFormDisplay(player, DRUID_FORM_BEAR, perk.Value);
                        break;
                    case PERK_EFFECT_DRUID_FORM_CAT:
                        sSmartstone->SetDruidFormDisplay(player, DRUID_FORM_CAT, perk.Value);
                        break;
                    case PERK_EFFECT_DRUID_FORM_TRAVEL:
                        sSmartstone->SetDruidFormDisplay(player, DRUID_FORM_TRAVEL, perk.Value);
                        break;
                    case PERK_EFFECT_DRUID_FORM_FLIGHT:
                        sSmartstone->SetDruidFormDisplay(player, DRUID_FORM_FLIGHT, perk.Value);
                        break;
                    case PERK_EFFECT_DRUID_FORM_AQUATIC:
                        sSmartstone->SetDruidFormDisplay(player, DRUID_FORM_AQUATIC, perk.Value);
                        break;
                    case PERK_EFFECT_DRUID_FORM_TREE:
                        sSmartstone->SetDruidFormDisplay(player, DRUID_FORM_TREE, perk.Value);
                        break;
                    case PERK_EFFECT_DRUID_FORM_MOONKIN:
                        sSmartstone->SetDruidFormDisplay(player, DRUID_FORM_MOONKIN, perk.Value);
                        break;
                    case PERK_EFFECT_SHAMAN_GHOST_WOLF:
                        sSmartstone->SetShamanFormDisplay(player, SHAMAN_FORM_GHOST_WOLF, perk.Value);
                        break;
                    case PERK_EFFECT_SHAMAN_FERAL_SPIRIT:
                        sSmartstone->SetShamanGuardianDisplay(player, SHAMAN_GUARDIAN_FERAL_SPIRIT, perk.Value);
                        break;
                    case PERK_EFFECT_PRIEST_SPIRIT_OF_REDEMPTION:
                        sSmartstone->SetPriestFormDisplay(player, PRIEST_FORM_SPIRIT_OF_REDEMPTION, perk.Value);
                        break;
                    case PERK_EFFECT_PRIEST_SHADOWFORM:
                        sSmartstone->SetPriestFormDisplay(player, PRIEST_FORM_SHADOW, perk.Value);
                        break;
                    case PERK_EFFECT_WARLOCK_PET_IMP:
                    case PERK_EFFECT_WARLOCK_PET_VOIDWALKER:
                    case PERK_EFFECT_WARLOCK_PET_FELHUNTER:
                    case PERK_EFFECT_WARLOCK_PET_SUCCUBUS:
                    case PERK_EFFECT_WARLOCK_PET_FELGUARD:
                    case PERK_EFFECT_WARLOCK_PET_DOOMGUARD:
                    {
                        // Slot index is positional — PERK_EFFECT_WARLOCK_PET_*
                        // lines up with WARLOCK_PET_* by construction.
                        uint8 slot = perk.Effect - PERK_EFFECT_WARLOCK_PET_IMP;
                        sSmartstone->SetWarlockPetDisplay(player, slot, perk.Value);
                        break;
                    }
                    case PERK_EFFECT_DK_GHOUL:
                        sSmartstone->SetDeathKnightGuardianDisplay(player, DK_GUARDIAN_GHOUL, perk.Value);
                        break;
                    case PERK_EFFECT_DK_ARMY_OF_THE_DEAD:
                        sSmartstone->SetDeathKnightGuardianDisplay(player, DK_GUARDIAN_ARMY_OF_THE_DEAD, perk.Value);
                        break;
                    case PERK_EFFECT_MAGE_WATER_ELEMENTAL:
                        sSmartstone->SetMageGuardianDisplay(player, MAGE_GUARDIAN_WATER_ELEMENTAL, perk.Value);
                        break;
                    case PERK_EFFECT_MAGE_POLYMORPH:
                        sSmartstone->SetMageSpellDisplay(player, MAGE_SPELL_POLYMORPH, perk.Value);
                        sSmartstone->SetMageSpellDisplay(player, MAGE_SPELL_WILD_POLYMORPH, 0);
                        break;
                    case PERK_EFFECT_MAGE_WILD_POLYMORPH:
                        sSmartstone->SetMageSpellDisplay(player, MAGE_SPELL_WILD_POLYMORPH, 1);
                        break;
                    default:
                        handled = false;
                        break;
                }

                if (handled)
                {
                    // Live-apply to the active form and summoned minions, so the
                    // player doesn't have to re-shift or resummon to see it.
                    sSmartstone->ReapplyActiveDruidFormDisplay(player);
                    sSmartstone->ReapplyActiveShamanFormDisplay(player);
                    sSmartstone->RefreshControlledMinionPerkDisplays(player);
                    ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_PERK_APPLIED, perk.Title);
                }
                else
                    ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_PERK_NO_IMPL, perk.Title, perk.Effect);
                break;
            }
            case ACTION_TYPE_TOKEN:
            {
                // Route the click through the claim command so the consume +
                // ack logic lives in one place (same pattern as the transmog
                // toggle). The command reports success/failure itself.
                ChatHandler(player->GetSession()).ParseCommands(
                    Acore::StringFormat(".smartstone token claim {}", actionId));

                // Re-render the list only while tokens remain. Once the last
                // one is claimed, return to the main menu quietly instead of
                // re-entering the now-empty category, which would show the
                // misleading "no tokens to claim" notice right after a
                // successful claim.
                if (sSmartstone->HasAccountTokens(player->GetSession()->GetAccountId(), Smartstone::HasChallengeMarker(player)))
                    ShowCategoryItems(CATEGORY_TOKENS, player, item, subscriptionLevel);
                else
                    ShowMainMenu(player, item, subscriptionLevel);
                return;
            }
            case ACTION_TYPE_NONE:
            case MAX_ACTION_TYPE:
            default:
            {
                // Invalid action type, show an error message
                ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_INVALID_ACTION_TYPE);
                break;
            }
        }

        // As default, after processing an action, we return to the main menu
        ShowMainMenu(player, item, subscriptionLevel);
    }

    bool OnUse(Player* player, Item* item, SpellCastTargets const& /*targets*/) override
    {
        if (!sSmartstone->IsSmartstoneEnabled())
            return false;

        // Check if smartstone data is properly initialized
        if (sSmartstone->MenuItems.empty())
        {
            ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_NOT_CONFIGURED);
            return false;
        }

        player->PlayerTalkClass->ClearMenus();

        ClearMenuHistory(player);

        uint8 subscriptionLevel = GetPlayerSubscriptionLevel(player);

        ShowMainMenu(player, item, subscriptionLevel);
        return false;
    }

    private:
        std::unordered_map<ObjectGuid, SmartstoneMenuState> _currentMenuState;

        /**
         * @brief Sets the current category ID for menu navigation tracking.
         * Used to remember which category the player is currently viewing, enabling proper
         * back navigation and state management when moving between menu levels.
         *
         * @param category The category ID to set as current (0 for main menu)
         */
        void SetLastCategory(Player* player, uint32 category) { _currentMenuState[player->GetGUID()].lastCategory = category; }

        /**
         * @brief Clears the current category by resetting it to 0 (main menu).
         * Used when returning to the main menu or resetting the smartstone state.
         * Called during initialization and when navigating back to the root level.
         */
        void ClearLastCategory(Player* player) { SetLastCategory(player, 0); }

        /**
         * @brief Resets pagination to the first page (page 0).
         * Called when initializing the smartstone interface or when starting fresh
         * navigation to ensure the user sees the first page of available items.
         */
        void ResetPagination(Player* player) { _currentMenuState[player->GetGUID()].currentPage = 0; }

        /**
         * @brief Advances to the next page in the current category.
         * Used when the player selects "Next page" to view more items in a category
         * that has more items than can fit on a single page (20 items per page).
         */
        void NextPage(Player* player) { ++_currentMenuState[player->GetGUID()].currentPage; }

        /**
         * @brief Goes back to the previous page in the current category.
         * Only decrements if current page is greater than 0 to prevent underflow.
         * Used when the player selects "Previous page" to view earlier items.
         */
        void PreviousPage(Player* player)
        {
            if (_currentMenuState[player->GetGUID()].currentPage)
                --_currentMenuState[player->GetGUID()].currentPage;
        }

        /**
         * @brief Saves the current menu state (page, category) to navigation history.
         * Creates a snapshot of the current menu state before navigating to a new category,
         * enabling the "Back" functionality to restore the exact previous state including
         * the current page number and category context.
         */
        void PushMenuState(Player* player) { sSmartstone->GetMenuStates(player->GetGUID()).emplace_back(_currentMenuState[player->GetGUID()]); }

        /**
         * @brief Clears all navigation history.
         * Used during smartstone initialization to start with a clean navigation state,
         * preventing stale history from previous sessions from affecting current navigation.
         */
        void ClearMenuHistory(Player* player) { sSmartstone->MenuStateHolder[player->GetGUID()].clear(); }

        uint8 GetPlayerSubscriptionLevel(Player* player) const
        {
            return player->IsGameMaster() ? 3 : player->GetPlayerSetting(SubsModName, SETTING_MEMBERSHIP_LEVEL).value;
        }

        void ShowMainMenu(Player* player, Item* item, uint8 subscriptionLevel)
        {
            ShowCategoryItems(CATEGORY_MAIN, player, item, subscriptionLevel);
        }

        // Per-observer opt-out toggles. Each label reflects current state, so
        // the single button doubles as on/off.
        void ShowDisplayOptions(Player* player, Item* item)
        {
            auto& menu = player->PlayerTalkClass->GetGossipMenu();
            int32 idx = 0;
            char const* eye = "|TInterface/icons/INV_Misc_Spyglass_03:30:30:-18:0|t ";

            menu.AddMenuItem(idx++, 0, Acore::StringFormat("{}{} other players' costumes",
                eye, sSmartstone->IsHidingCostumes(player) ? "Show" : "Hide"),
                0, sSmartstone->GetActionTypeId(ACTION_TYPE_UTIL, SMARTSTONE_ACTION_TOGGLE_HIDE_COSTUMES), "", 0);

            menu.AddMenuItem(idx++, 0, Acore::StringFormat("{}{} other players' form skins",
                eye, sSmartstone->IsHidingForms(player) ? "Show" : "Hide"),
                0, sSmartstone->GetActionTypeId(ACTION_TYPE_UTIL, SMARTSTONE_ACTION_TOGGLE_HIDE_FORMS), "", 0);

            menu.AddMenuItem(idx++, 0, Acore::StringFormat("{}{} other players' minion skins",
                eye, sSmartstone->IsHidingMinions(player) ? "Show" : "Hide"),
                0, sSmartstone->GetActionTypeId(ACTION_TYPE_UTIL, SMARTSTONE_ACTION_TOGGLE_HIDE_MINIONS), "", 0);

            // mod-transmog integration: only when transmog is active server-side.
            if (sSmartstone->IsTransmogToggleEnabled())
                menu.AddMenuItem(idx++, 0, Acore::StringFormat("{}{} other players' transmog",
                    eye, player->GetPlayerSetting(TRANSMOG_SETTING_NS, TRANSMOG_SETTING_HIDE).value ? "Show" : "Hide"),
                    0, sSmartstone->GetActionTypeId(ACTION_TYPE_UTIL, SMARTSTONE_ACTION_TOGGLE_TRANSMOG), "", 0);

            menu.AddMenuItem(idx++, GOSSIP_ICON_DOT, "Back", 0,
                sSmartstone->GetActionTypeId(ACTION_TYPE_UTIL, SMARTSTONE_ACTION_BACK), "", 0);

            SetLastCategory(player, CATEGORY_DISPLAY_OPTIONS);
            player->PlayerTalkClass->SendGossipMenu(
                sSmartstone->GetNPCTextForCategory(0, CATEGORY_DISPLAY_OPTIONS), item->GetGUID());
        }

        // Per-type announcer opt-outs backed by the core ac_default announcer
        // flags (same state as .settings announcer). Each label reflects the
        // current state, so the single button doubles as enable/disable.
        void ShowAnnouncementOptions(Player* player, Item* item)
        {
            auto& menu = player->PlayerTalkClass->GetGossipMenu();
            int32 idx = 0;
            // Icon mirrors the current state: a bell while the announcer rings,
            // the Silence spell icon while it's muted.
            char const* bell    = "|TInterface/icons/INV_Misc_Bell_01:30:30:-18:0|t ";
            char const* silence = "|TInterface/icons/Spell_Holy_Silence:30:30:-18:0|t ";

            PlayerSetting setting = player->GetPlayerSetting(AzerothcorePSSource, SETTING_ANNOUNCER_FLAGS);
            for (auto const& toggle : ANNOUNCER_TOGGLES)
            {
                bool const disabled = setting.HasFlag(toggle.flag);
                menu.AddMenuItem(idx++, 0, Acore::StringFormat("{}{} {}",
                    disabled ? silence : bell, disabled ? "Enable" : "Disable", toggle.menuText),
                    0, sSmartstone->GetActionTypeId(ACTION_TYPE_UTIL, toggle.action), "", 0);
            }

            menu.AddMenuItem(idx++, GOSSIP_ICON_DOT, "Back", 0,
                sSmartstone->GetActionTypeId(ACTION_TYPE_UTIL, SMARTSTONE_ACTION_BACK), "", 0);

            SetLastCategory(player, CATEGORY_ANNOUNCEMENTS);
            player->PlayerTalkClass->SendGossipMenu(
                sSmartstone->GetNPCTextForCategory(0, CATEGORY_ANNOUNCEMENTS), item->GetGUID());
        }

        // Tokens are per-account rows, so this list is built live from the
        // auth DB rather than the static MenuItems table. Empty means the last
        // one was just consumed (or a crafted client reached here) — inform and
        // drop back to the main menu.
        void ShowTokens(Player* player, Item* item)
        {
            player->PlayerTalkClass->ClearMenus();

            uint32 accountId = player->GetSession()->GetAccountId();
            std::vector<SmartstoneToken> tokens = sSmartstone->GetAccountTokens(accountId, Smartstone::HasChallengeMarker(player));

            if (tokens.empty())
            {
                ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_TOKEN_NONE_AVAILABLE);
                ClearMenuHistory(player);
                ShowMainMenu(player, item, GetPlayerSubscriptionLevel(player));
                return;
            }

            auto& menu = player->PlayerTalkClass->GetGossipMenu();
            LocaleConstant locale = player->GetSession()->GetSessionDbLocaleIndex();
            int32 idx = 0;

            for (auto const& token : tokens)
            {
                std::string label = "|TInterface/icons/INV_Scroll_03:30:30:-18:0|t ";
                label += Smartstone::GetTokenDisplayName(token.Type, token.Data, locale);
                menu.AddMenuItem(idx++, GOSSIP_ICON_CHAT, label, 0,
                    sSmartstone->GetActionTypeId(ACTION_TYPE_TOKEN, token.Id), "", 0);
            }

            menu.AddMenuItem(idx++, GOSSIP_ICON_DOT, "Back", 0,
                sSmartstone->GetActionTypeId(ACTION_TYPE_UTIL, SMARTSTONE_ACTION_BACK), "", 0);

            SetLastCategory(player, CATEGORY_TOKENS);
            player->PlayerTalkClass->SendGossipMenu(
                sSmartstone->GetNPCTextForCategory(0, CATEGORY_TOKENS), item->GetGUID());
        }

        void ShowCategoryItems(uint32 ParentCategoryId, Player* player, Item* item, uint8 subscriptionLevel, uint8 currentPage = 0)
        {
            player->PlayerTalkClass->ClearMenus();

            // Update current page
            _currentMenuState[player->GetGUID()].currentPage = currentPage;

            // Toggles are rendered in C++, not from DB services. If disabled,
            // fall through to the "category not found" path (back to main).
            if (ParentCategoryId == CATEGORY_DISPLAY_OPTIONS && sSmartstone->IsDisplayOptOutEnabled())
            {
                ShowDisplayOptions(player, item);
                return;
            }

            if (ParentCategoryId == CATEGORY_ANNOUNCEMENTS && sSmartstone->IsQueueAnnouncerEnabled())
            {
                ShowAnnouncementOptions(player, item);
                return;
            }

            // Tokens are rendered in C++ from the account's live token rows.
            if (ParentCategoryId == CATEGORY_TOKENS)
            {
                ShowTokens(player, item);
                return;
            }

            // Check if category exists
            if (sSmartstone->MenuItems.find(ParentCategoryId) == sSmartstone->MenuItems.end())
            {
                ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_CATEGORY_NOT_FOUND);

                ClearMenuHistory(player);
                ShowMainMenu(player, item, GetPlayerSubscriptionLevel(player));
                return;
            }

            auto const& menuItems = sSmartstone->MenuItems[ParentCategoryId];
            auto& expireInfo = sSmartstone->ServiceExpireInfo[player->GetGUID().GetCounter()];

            std::map<uint32, tm> expireInfoMap;
            for (auto const& info : expireInfo)
                expireInfoMap[info.ServiceId] = Acore::Time::TimeBreakdown(info.ExpirationTime);

            int32 menuItemIndex = 0;
            uint32 itemsPerPage = 20;
            uint32 pageNumber = currentPage;

            /**
             * Utility buttons
             */
            if (player->GetCompanionPet())
                player->PlayerTalkClass->GetGossipMenu().AddMenuItem(menuItemIndex++, 0,
                    "|TInterface/icons/Spell_Nature_SpiritWolf:30:30:-18:0|t Unsummon current companion",
                    0, sSmartstone->GetActionTypeId(ACTION_TYPE_UTIL, SMARTSTONE_ACTION_UNSUMMON_COMPANION), "", 0);

            if (player->GetGuardianPet())
                player->PlayerTalkClass->GetGossipMenu().AddMenuItem(menuItemIndex++, 0,
                    "|TInterface/icons/Spell_Nature_SpiritWolf:30:30:-18:0|t Unsummon current pet",
                    0, sSmartstone->GetActionTypeId(ACTION_TYPE_UTIL, SMARTSTONE_ACTION_UNSUMMON_PET), "", 0);

            if (sSmartstone->GetCurrentCostume(player))
                player->PlayerTalkClass->GetGossipMenu().AddMenuItem(menuItemIndex++, 0,
                    "|TInterface/PaperDollInfoFrame/UI-GearManager-Undo:30:30:-18:0|t Remove current costume",
                    0, sSmartstone->GetActionTypeId(ACTION_TYPE_UTIL, SMARTSTONE_ACTION_REMOVE_COSTUME), "", 0);

            if (sSmartstone->GetCurrentAura(player))
                player->PlayerTalkClass->GetGossipMenu().AddMenuItem(menuItemIndex++, 0,
                    "|TInterface/icons/Spell_Nature_WispSplode:30:30:-18:0|t Remove current aura",
                    0, sSmartstone->GetActionTypeId(ACTION_TYPE_UTIL, SMARTSTONE_ACTION_REMOVE_AURA), "", 0);

            if (sSmartstone->GetDruidFormDisplay(player, DRUID_FORM_BEAR))
                player->PlayerTalkClass->GetGossipMenu().AddMenuItem(menuItemIndex++, 0,
                    "|TInterface/PaperDollInfoFrame/UI-GearManager-Undo:30:30:-18:0|t Reset Bear Form display",
                    0, sSmartstone->GetActionTypeId(ACTION_TYPE_UTIL, SMARTSTONE_ACTION_RESET_BEAR_FORM), "", 0);

            if (sSmartstone->GetDruidFormDisplay(player, DRUID_FORM_CAT))
                player->PlayerTalkClass->GetGossipMenu().AddMenuItem(menuItemIndex++, 0,
                    "|TInterface/PaperDollInfoFrame/UI-GearManager-Undo:30:30:-18:0|t Reset Cat Form display",
                    0, sSmartstone->GetActionTypeId(ACTION_TYPE_UTIL, SMARTSTONE_ACTION_RESET_CAT_FORM), "", 0);

            if (sSmartstone->GetDruidFormDisplay(player, DRUID_FORM_TRAVEL))
                player->PlayerTalkClass->GetGossipMenu().AddMenuItem(menuItemIndex++, 0,
                    "|TInterface/PaperDollInfoFrame/UI-GearManager-Undo:30:30:-18:0|t Reset Travel Form display",
                    0, sSmartstone->GetActionTypeId(ACTION_TYPE_UTIL, SMARTSTONE_ACTION_RESET_TRAVEL_FORM), "", 0);

            if (sSmartstone->GetDruidFormDisplay(player, DRUID_FORM_FLIGHT))
                player->PlayerTalkClass->GetGossipMenu().AddMenuItem(menuItemIndex++, 0,
                    "|TInterface/PaperDollInfoFrame/UI-GearManager-Undo:30:30:-18:0|t Reset Flight Form display",
                    0, sSmartstone->GetActionTypeId(ACTION_TYPE_UTIL, SMARTSTONE_ACTION_RESET_FLIGHT_FORM), "", 0);

            if (sSmartstone->GetDruidFormDisplay(player, DRUID_FORM_AQUATIC))
                player->PlayerTalkClass->GetGossipMenu().AddMenuItem(menuItemIndex++, 0,
                    "|TInterface/PaperDollInfoFrame/UI-GearManager-Undo:30:30:-18:0|t Reset Aquatic Form display",
                    0, sSmartstone->GetActionTypeId(ACTION_TYPE_UTIL, SMARTSTONE_ACTION_RESET_AQUATIC_FORM), "", 0);

            if (sSmartstone->GetDruidFormDisplay(player, DRUID_FORM_TREE))
                player->PlayerTalkClass->GetGossipMenu().AddMenuItem(menuItemIndex++, 0,
                    "|TInterface/PaperDollInfoFrame/UI-GearManager-Undo:30:30:-18:0|t Reset Tree of Life display",
                    0, sSmartstone->GetActionTypeId(ACTION_TYPE_UTIL, SMARTSTONE_ACTION_RESET_TREE_FORM), "", 0);

            if (sSmartstone->GetDruidFormDisplay(player, DRUID_FORM_MOONKIN))
                player->PlayerTalkClass->GetGossipMenu().AddMenuItem(menuItemIndex++, 0,
                    "|TInterface/PaperDollInfoFrame/UI-GearManager-Undo:30:30:-18:0|t Reset Moonkin Form display",
                    0, sSmartstone->GetActionTypeId(ACTION_TYPE_UTIL, SMARTSTONE_ACTION_RESET_MOONKIN_FORM), "", 0);

            if (sSmartstone->GetShamanFormDisplay(player, SHAMAN_FORM_GHOST_WOLF))
                player->PlayerTalkClass->GetGossipMenu().AddMenuItem(menuItemIndex++, 0,
                    "|TInterface/PaperDollInfoFrame/UI-GearManager-Undo:30:30:-18:0|t Reset Ghost Wolf display",
                    0, sSmartstone->GetActionTypeId(ACTION_TYPE_UTIL, SMARTSTONE_ACTION_RESET_GHOST_WOLF_FORM), "", 0);

            if (sSmartstone->GetShamanGuardianDisplay(player, SHAMAN_GUARDIAN_FERAL_SPIRIT))
                player->PlayerTalkClass->GetGossipMenu().AddMenuItem(menuItemIndex++, 0,
                    "|TInterface/PaperDollInfoFrame/UI-GearManager-Undo:30:30:-18:0|t Reset Feral Spirit display",
                    0, sSmartstone->GetActionTypeId(ACTION_TYPE_UTIL, SMARTSTONE_ACTION_RESET_FERAL_SPIRITS), "", 0);

            if (sSmartstone->GetDeathKnightGuardianDisplay(player, DK_GUARDIAN_GHOUL))
                player->PlayerTalkClass->GetGossipMenu().AddMenuItem(menuItemIndex++, 0,
                    "|TInterface/PaperDollInfoFrame/UI-GearManager-Undo:30:30:-18:0|t Reset Ghoul appearance",
                    0, sSmartstone->GetActionTypeId(ACTION_TYPE_UTIL, SMARTSTONE_ACTION_RESET_GHOUL), "", 0);

            if (sSmartstone->GetDeathKnightGuardianDisplay(player, DK_GUARDIAN_ARMY_OF_THE_DEAD))
                player->PlayerTalkClass->GetGossipMenu().AddMenuItem(menuItemIndex++, 0,
                    "|TInterface/PaperDollInfoFrame/UI-GearManager-Undo:30:30:-18:0|t Reset Army of the Dead appearance",
                    0, sSmartstone->GetActionTypeId(ACTION_TYPE_UTIL, SMARTSTONE_ACTION_RESET_ARMY_OF_THE_DEAD), "", 0);

            if (sSmartstone->GetMageGuardianDisplay(player, MAGE_GUARDIAN_WATER_ELEMENTAL))
                player->PlayerTalkClass->GetGossipMenu().AddMenuItem(menuItemIndex++, 0,
                    "|TInterface/PaperDollInfoFrame/UI-GearManager-Undo:30:30:-18:0|t Reset Water Elemental appearance",
                    0, sSmartstone->GetActionTypeId(ACTION_TYPE_UTIL, SMARTSTONE_ACTION_RESET_WATER_ELEMENTAL), "", 0);

            if (sSmartstone->GetMageSpellDisplay(player, MAGE_SPELL_POLYMORPH)
                || sSmartstone->GetMageSpellDisplay(player, MAGE_SPELL_WILD_POLYMORPH))
                player->PlayerTalkClass->GetGossipMenu().AddMenuItem(menuItemIndex++, 0,
                    "|TInterface/PaperDollInfoFrame/UI-GearManager-Undo:30:30:-18:0|t Reset Polymorph appearance",
                    0, sSmartstone->GetActionTypeId(ACTION_TYPE_UTIL, SMARTSTONE_ACTION_RESET_POLYMORPH), "", 0);

            if (sSmartstone->GetPriestFormDisplay(player, PRIEST_FORM_SPIRIT_OF_REDEMPTION))
                player->PlayerTalkClass->GetGossipMenu().AddMenuItem(menuItemIndex++, 0,
                    "|TInterface/PaperDollInfoFrame/UI-GearManager-Undo:30:30:-18:0|t Reset Spirit of Redemption display",
                    0, sSmartstone->GetActionTypeId(ACTION_TYPE_UTIL, SMARTSTONE_ACTION_RESET_SPIRIT_OF_REDEMPTION), "", 0);

            if (sSmartstone->GetPriestFormDisplay(player, PRIEST_FORM_SHADOW))
                player->PlayerTalkClass->GetGossipMenu().AddMenuItem(menuItemIndex++, 0,
                    "|TInterface/PaperDollInfoFrame/UI-GearManager-Undo:30:30:-18:0|t Reset Shadowform display",
                    0, sSmartstone->GetActionTypeId(ACTION_TYPE_UTIL, SMARTSTONE_ACTION_RESET_SHADOWFORM), "", 0);

            // Per-pet warlock resets, matching the druid one-button-per-form
            // pattern. Each button only shows when its slot has a value.
            if (player->getClass() == CLASS_WARLOCK)
            {
                static constexpr struct { uint8 slot; uint32 action; char const* label; } warlockPetResets[] =
                {
                    { WARLOCK_PET_IMP,        SMARTSTONE_ACTION_RESET_WARLOCK_PET_IMP,        "Reset Imp appearance"        },
                    { WARLOCK_PET_VOIDWALKER, SMARTSTONE_ACTION_RESET_WARLOCK_PET_VOIDWALKER, "Reset Voidwalker appearance" },
                    { WARLOCK_PET_FELHUNTER,  SMARTSTONE_ACTION_RESET_WARLOCK_PET_FELHUNTER,  "Reset Felhunter appearance"  },
                    { WARLOCK_PET_SUCCUBUS,   SMARTSTONE_ACTION_RESET_WARLOCK_PET_SUCCUBUS,   "Reset Succubus appearance"   },
                    { WARLOCK_PET_FELGUARD,   SMARTSTONE_ACTION_RESET_WARLOCK_PET_FELGUARD,   "Reset Felguard appearance"   },
                    { WARLOCK_PET_DOOMGUARD,  SMARTSTONE_ACTION_RESET_WARLOCK_PET_DOOMGUARD,  "Reset Doomguard appearance"  },
                };

                for (auto const& r : warlockPetResets)
                    if (sSmartstone->GetWarlockPetDisplay(player, r.slot))
                        player->PlayerTalkClass->GetGossipMenu().AddMenuItem(menuItemIndex++, 0,
                            (std::string("|TInterface/PaperDollInfoFrame/UI-GearManager-Undo:30:30:-18:0|t ") + r.label).c_str(),
                            0, sSmartstone->GetActionTypeId(ACTION_TYPE_UTIL, r.action), "", 0);
            }

            /**
             * Paginated items
             */
            uint32 shownCount = 0;
            uint32 skipped = 0;
            uint32 totalVisible = 0;

            for (uint32 idx = 0; idx < menuItems.size(); ++idx)
            {
                const auto& menuItem = menuItems[idx];
                bool available = false;

                // Availability checks
                if (menuItem.ServiceType == ACTION_TYPE_PET)
                {
                    auto pet = sSmartstone->GetPetData(menuItem.ItemId, ACTION_TYPE_PET);
                    if (pet.CreatureId && sSmartstone->IsPetAvailable(player, pet, subscriptionLevel))
                        available = true;
                }
                else if (menuItem.ServiceType == ACTION_TYPE_COMPANION)
                {
                    auto pet = sSmartstone->GetPetData(menuItem.ItemId, ACTION_TYPE_COMPANION);
                    if (pet.CreatureId && sSmartstone->IsPetAvailable(player, pet, subscriptionLevel))
                        available = true;
                }
                else if (menuItem.ServiceType == ACTION_TYPE_COSTUME)
                {
                    if (sSmartstone->IsServiceAvailable(player, "#costume", menuItem.ItemId - 20000)
                        || subscriptionLevel >= menuItem.SubscriptionLevelRequired)
                        available = true;
                }
                else if (menuItem.ServiceType == ACTION_TYPE_AURA)
                {
                    if (sSmartstone->IsServiceAvailable(player, "#aura", menuItem.ItemId)
                        || subscriptionLevel >= menuItem.SubscriptionLevelRequired)
                        available = true;
                }
                else if (menuItem.ServiceType == ACTION_TYPE_CATEGORY)
                {
                    if (sSmartstone->IsServiceAvailable(player, "#category", menuItem.ItemId)
                        || subscriptionLevel >= menuItem.SubscriptionLevelRequired)
                        available = true;

                    // Class-gating for class-perk subcategories: only the
                    // subcategory matching the player's class is visible.
                    if (available && Smartstone::IsClassPerkSubcategory(menuItem.ItemId))
                    {
                        if (menuItem.ItemId != Smartstone::GetClassPerkCategoryForClass(player->getClass()))
                            available = false;
                    }

                    // Hide module-integration subcategories when the upstream module is disabled.
                    if (menuItem.ItemId == CATEGORY_SCROLL_OF_RESURRECTION && !sSmartstone->IsResScrollEnabled())
                        available = false;

                    if (menuItem.ItemId == CATEGORY_DISPLAY_OPTIONS && !sSmartstone->IsDisplayOptOutEnabled())
                        available = false;

                    if (menuItem.ItemId == CATEGORY_ANNOUNCEMENTS && !sSmartstone->IsQueueAnnouncerEnabled())
                        available = false;

                    // Only surface the Tokens category when the account has
                    // something this character can claim (restore tokens are
                    // challenge-only). Light indexed query, gossip-open only.
                    if (menuItem.ItemId == CATEGORY_TOKENS
                        && !sSmartstone->HasAccountTokens(player->GetSession()->GetAccountId(), Smartstone::HasChallengeMarker(player)))
                        available = false;

                    // Challenge characters are on a fixed XP regime — mirrors the
                    // exclusion in mod-resurrection-scroll so the menu doesn't offer
                    // toggles that would do nothing for them.
                    if (menuItem.ItemId == CATEGORY_XP_RATES && Smartstone::IsChallengeCharacter(player))
                        available = false;
                }
                else if (menuItem.ServiceType == ACTION_TYPE_SERVICE)
                {
                    // Hide module-integration toggles when the upstream module is disabled.
                    bool gated = menuItem.ItemId == SERVICE_JOYOUS_JOURNEYS && !sSmartstone->IsJoyousJourneysActive();

                    // Same challenge-character gate as the parent category, in case
                    // these services ever surface outside it.
                    if (!gated && Smartstone::IsChallengeCharacter(player)
                        && (menuItem.ItemId == SERVICE_XP_RATE_2X
                         || menuItem.ItemId == SERVICE_XP_RATE_1X
                         || menuItem.ItemId == SERVICE_XP_RATE_DISABLED
                         || menuItem.ItemId == SERVICE_JOYOUS_JOURNEYS))
                        gated = true;

                    if (!gated && subscriptionLevel >= menuItem.SubscriptionLevelRequired)
                        available = true;
                }
                else if (menuItem.ServiceType == ACTION_TYPE_VEHICLE)
                {
                    if (sSmartstone->IsServiceAvailable(player, "#vehicle", menuItem.ItemId)
                        || subscriptionLevel >= menuItem.SubscriptionLevelRequired)
                        available = true;
                } else if (menuItem.ServiceType == ACTION_TYPE_MOUNT)
                {
                    if (sSmartstone->IsServiceAvailable(player, "#mount", menuItem.ItemId)
                        || subscriptionLevel >= menuItem.SubscriptionLevelRequired)
                        available = true;
                }
                else if (menuItem.ServiceType == ACTION_TYPE_PERK)
                {
                    // Perks are strictly unlock-gated — no subscription-level
                    // fallback. GM / debug still bypass via IsServiceAvailable.
                    // Belt-and-braces: the loader already places perks under
                    // a class subcategory, but check the player's class too.
                    uint32 perkCat = Smartstone::GetClassPerkCategoryForClass(player->getClass());
                    if (ParentCategoryId == perkCat
                        && sSmartstone->IsPerkUnlocked(player, menuItem.ItemId))
                        available = true;
                }

                if (!available)
                    continue;

                totalVisible++;

                // Skip until correct page start
                if (skipped < pageNumber * itemsPerPage)
                {
                    skipped++;
                    continue;
                }

                if (shownCount >= itemsPerPage)
                    break;

                // Add item to gossip
                if (menuItem.ServiceType == ACTION_TYPE_PET)
                {
                    auto pet = sSmartstone->GetPetData(menuItem.ItemId, ACTION_TYPE_PET);
                    std::string expireMsg;
                    if (expireInfoMap[pet.CreatureId].tm_year && expireInfoMap[pet.CreatureId].tm_year != 1900)
                        expireMsg = Acore::StringFormat("\n(Expires: {:%Y-%m-%d %H:%M})", expireInfoMap[pet.CreatureId]);

                    player->PlayerTalkClass->GetGossipMenu().AddMenuItem(
                        menuItemIndex++, 0, pet.Description + expireMsg, 0,
                        sSmartstone->GetActionTypeId(ACTION_TYPE_PET, pet.CreatureId), "", 0);
                }
                else if (menuItem.ServiceType == ACTION_TYPE_COMPANION)
                {
                    auto pet = sSmartstone->GetPetData(menuItem.ItemId, ACTION_TYPE_COMPANION);
                    player->PlayerTalkClass->GetGossipMenu().AddMenuItem(
                        menuItemIndex++, 0, pet.Description, 0,
                        sSmartstone->GetActionTypeId(ACTION_TYPE_COMPANION, pet.CreatureId), "", 0);
                }
                else if (menuItem.ServiceType == ACTION_TYPE_COSTUME)
                {
                    SmartstoneCostumeData costume = sSmartstone->GetCostumeData(menuItem.ItemId);
                    if (costume.Id)
                        player->PlayerTalkClass->GetGossipMenu().AddMenuItem(
                            menuItemIndex++, GOSSIP_ICON_TABARD, costume.Description, 0,
                            sSmartstone->GetActionTypeId(ACTION_TYPE_COSTUME, costume.Id), "", 0);
                }
                else if (menuItem.ServiceType == ACTION_TYPE_AURA)
                {
                    player->PlayerTalkClass->GetGossipMenu().AddMenuItem(
                        menuItemIndex++, GOSSIP_ICON_CHAT, menuItem.Text, 0,
                        sSmartstone->GetActionTypeId(ACTION_TYPE_AURA, menuItem.ItemId), "", 0);
                }
                else if (menuItem.ServiceType == ACTION_TYPE_CATEGORY)
                {
                    player->PlayerTalkClass->GetGossipMenu().AddMenuItem(
                        menuItemIndex++, GOSSIP_ICON_CHAT, menuItem.Text, 0,
                        sSmartstone->GetActionTypeId(ACTION_TYPE_CATEGORY, menuItem.ItemId), "", 0);
                }
                else if (menuItem.ServiceType == ACTION_TYPE_SERVICE)
                {
                    // Toggle-style services swap their displayed label based on the player's current
                    // state. The action handler keys off the same state, so the button is never
                    // ambiguous.
                    std::string serviceLabel = menuItem.Text;
                    if (menuItem.ItemId == SERVICE_XP_RATE_DISABLED && player->HasPlayerFlag(PLAYER_FLAGS_NO_XP_GAIN))
                        serviceLabel = XP_RATE_ENABLE_BUTTON_TEXT;
                    else if (menuItem.ItemId == SERVICE_JOYOUS_JOURNEYS)
                    {
                        uint32 jjOptOut = player->GetPlayerSetting(WEEKEND_XP_SETTING_NS, WEEKEND_XP_SETTING_JJ).value;
                        if (jjOptOut != 0)
                            serviceLabel = JOYOUS_JOURNEYS_ENABLE_BUTTON_TEXT;
                    }
                    else if (menuItem.ItemId == SERVICE_RES_SCROLL_BONUS)
                    {
                        uint32 rosOptOut = player->GetPlayerSetting(MOD_ROS_STRING_NS, MOD_ROS_SETTING_DISABLE).value;
                        if (rosOptOut != 0)
                            serviceLabel = RES_SCROLL_ENABLE_BUTTON_TEXT;
                    }

                    player->PlayerTalkClass->GetGossipMenu().AddMenuItem(
                        menuItemIndex++, GOSSIP_ICON_CHAT, serviceLabel, 0,
                        sSmartstone->GetActionTypeId(ACTION_TYPE_SERVICE, menuItem.ItemId), "", 0);
                }
                else if (menuItem.ServiceType == ACTION_TYPE_VEHICLE)
                {
                    player->PlayerTalkClass->GetGossipMenu().AddMenuItem(
                        menuItemIndex++, GOSSIP_ICON_CHAT, menuItem.Text, 0,
                        sSmartstone->GetActionTypeId(ACTION_TYPE_VEHICLE, menuItem.ItemId), "", 0);
                } else if (menuItem.ServiceType == ACTION_TYPE_MOUNT)
                {
                    player->PlayerTalkClass->GetGossipMenu().AddMenuItem(
                        menuItemIndex++, GOSSIP_ICON_CHAT, menuItem.Text, 0,
                        sSmartstone->GetActionTypeId(ACTION_TYPE_MOUNT, menuItem.ItemId), "", 0);
                }
                else if (menuItem.ServiceType == ACTION_TYPE_PERK)
                {
                    player->PlayerTalkClass->GetGossipMenu().AddMenuItem(
                        menuItemIndex++, GOSSIP_ICON_CHAT, menuItem.Text, 0,
                        sSmartstone->GetActionTypeId(ACTION_TYPE_PERK, menuItem.ItemId), "", 0);
                }

                shownCount++;
            }

            /**
             * Navigation buttons
             */
            if (menuItemIndex == 0)
            {
                player->PlayerTalkClass->GetGossipMenu().AddMenuItem(menuItemIndex++, GOSSIP_ICON_TALK,
                    *ChatHandler(player->GetSession()).GetModuleString(ModName, LANG_MOD_NO_ACTIONS), 0,
                    sSmartstone->GetActionTypeId(ACTION_TYPE_UTIL, SMARTSTONE_ACTION_NONE), "", 0);
            }
            else
            {
                if ((pageNumber + 1) * itemsPerPage < totalVisible)
                    player->PlayerTalkClass->GetGossipMenu().AddMenuItem(menuItemIndex++, GOSSIP_ICON_DOT,
                        "|TInterface/icons/Spell_ChargePositive:30:30:-18:0|t Next page",
                        0, sSmartstone->GetActionTypeId(ACTION_TYPE_UTIL, SMARTSTONE_ACTION_NEXT_PAGE), "", 0);

                if (pageNumber > 0)
                    player->PlayerTalkClass->GetGossipMenu().AddMenuItem(menuItemIndex++, GOSSIP_ICON_DOT,
                        "|TInterface/icons/Spell_ChargeNegative:30:30:-18:0|t Previous page",
                        0, sSmartstone->GetActionTypeId(ACTION_TYPE_UTIL, SMARTSTONE_ACTION_LAST_PAGE), "", 0);
            }

            // Back button
            if (ParentCategoryId != CATEGORY_MAIN)
                player->PlayerTalkClass->GetGossipMenu().AddMenuItem(menuItemIndex++, GOSSIP_ICON_DOT,
                    "Back", 0, sSmartstone->GetActionTypeId(ACTION_TYPE_UTIL, SMARTSTONE_ACTION_BACK), "", 0);

            SetLastCategory(player, ParentCategoryId);
            player->PlayerTalkClass->SendGossipMenu(sSmartstone->GetNPCTextForCategory(0, ParentCategoryId), item->GetGUID());
        }
    };

class mod_chromiecraft_smartstone_worldscript : public WorldScript
{
public:
    mod_chromiecraft_smartstone_worldscript() : WorldScript("mod_chromiecraft_smartstone_worldscript") { }

    void OnAfterConfigLoad(bool reload) override
    {
        sSmartstone->SetEnabled(sConfigMgr->GetOption<bool>("ModChromiecraftSmartstone.Enable", false));
        sSmartstone->SetBarberDuration(Seconds(sConfigMgr->GetOption<int32>("ModChromiecraftSmartstone.Features.BarberDuration", 300)));
        sSmartstone->SetSmartstoneItemID(sConfigMgr->GetOption<uint32>("ModChromiecraftSmartstone.ItemID", 32547));
        sSmartstone->SetCanUseInArena(sConfigMgr->GetOption("ModChromiecraftSmartstone.CanUseInArena", false));
        sSmartstone->SetCanUseInBG(sConfigMgr->GetOption("ModChromiecraftSmartstone.CanUseInBg", false));
        sSmartstone->SetCanUseInCombat(sConfigMgr->GetOption("ModChromiecraftSmartstone.CanUseInCombat", false));
        sSmartstone->SetCanUseInPvP(sConfigMgr->GetOption("ModChromiecraftSmartstone.CanUseInPvP", false));
        sSmartstone->SetDebugEnabled(sConfigMgr->GetOption("ModChromiecraftSmartstone.Debug", false));
        sSmartstone->SetIndividualCostumeCooldowns(sConfigMgr->GetOption("ModChromiecraftSmartstone.IndividualCostumeCooldowns", false));
        sSmartstone->SetCostumeConvertEnabled(sConfigMgr->GetOption<bool>("ModChromiecraftSmartstone.CostumeConvert.Enable", false));
        sSmartstone->SetMailUnlocksEnabled(sConfigMgr->GetOption<bool>("ModChromiecraftSmartstone.UnlockMail.Enable", false));
        sSmartstone->SetJoyousJourneysActive(sConfigMgr->GetOption<bool>("XPWeekend.IsJoyousJourneysActive", false));
        sSmartstone->SetResScrollEnabled(sConfigMgr->GetOption<bool>("ModResurrectionScroll.Enable", false));
        sSmartstone->SetChallengeXpResetEnabled(sConfigMgr->GetOption<bool>("ModChromiecraftSmartstone.ChallengeXpReset.Enable", true));
        sSmartstone->SetDisplayOptOutEnabled(sConfigMgr->GetOption<bool>("ModChromiecraftSmartstone.DisplayOptOut.Enable", true));
        // Mirror mod-transmog's master switch so the transmog entry only shows when transmog is active.
        sSmartstone->SetTransmogToggleEnabled(sConfigMgr->GetOption<bool>("Transmogrification.Enable", false));
        sSmartstone->SetQueueAnnouncerEnabled(sConfigMgr->GetOption<bool>("ModChromiecraftSmartstone.QueueAnnouncer.Enable", true));
        sSmartstone->SetAnnouncerDisablePvpOnCreate(sConfigMgr->GetOption<bool>("ModChromiecraftSmartstone.QueueAnnouncer.DisablePvpOnCreate", true));

        if (!reload)
            sSmartstone->LoadSmartstoneData();
    }
};

class mod_chromiecraft_smartstone_playerscript : public PlayerScript
{
public:
    mod_chromiecraft_smartstone_playerscript() : PlayerScript("mod_chromiecraft_smartstone_playerscript") { }

    void OnPlayerCreate(Player* player) override
    {
        if (!sSmartstone->IsSmartstoneEnabled() || !sSmartstone->IsAnnouncerDisablePvpOnCreate())
            return;

        // Runs in the post-save async callback (the character row is already
        // written and this transient Player is discarded right after), so the
        // in-memory UpdatePlayerSetting path would be lost — write the row by
        // GUID instead. ANNOUNCER_FLAG_DISABLE_PVP_ALL covers bg + arena queue
        // and PvP start; server broadcasts are left on.
        PlayerSettingsStore::UpdateSetting(player->GetGUID().GetCounter(), AzerothcorePSSource,
            SETTING_ANNOUNCER_FLAGS, ANNOUNCER_FLAG_DISABLE_PVP_ALL);
    }

    void OnPlayerLogin(Player* player) override
    {
        if (sSmartstone->IsSmartstoneEnabled())
        {
            sSmartstone->LoadAccountSettings(player->GetSession()->GetAccountId());

            // Re-apply druid / shaman form display overrides after the
            // engine finishes restoring auras / display id from saved
            // character data.
            player->m_Events.AddEventAtOffset([player] {
                sSmartstone->ReapplyActiveDruidFormDisplay(player);
                sSmartstone->ReapplyActiveShamanFormDisplay(player);
            }, 1s);

            // Remind the player of any unclaimed account tokens, delayed so
            // the notice lands after the login / MOTD spam rather than under it.
            // Restore tokens are only announced to challenge characters — the
            // same filter the menu applies.
            player->m_Events.AddEventAtOffset([player] {
                std::vector<SmartstoneToken> tokens = sSmartstone->GetAccountTokens(
                    player->GetSession()->GetAccountId(), Smartstone::HasChallengeMarker(player));
                if (tokens.empty())
                    return;

                ChatHandler handler(player->GetSession());
                LocaleConstant locale = player->GetSession()->GetSessionDbLocaleIndex();
                for (auto const& token : tokens)
                    handler.PSendModuleSysMessage(ModName, LANG_MOD_TOKEN_LOGIN_NOTICE,
                        Smartstone::GetTokenDisplayName(token.Type, token.Data, locale), token.Id);
            }, 3s);
        }
    }

    void OnPlayerBeforeLogout(Player* player) override
    {
        if (sSmartstone->IsSmartstoneEnabled())
        {
            sSmartstone->removeCurrentAura(player);
            sSmartstone->ClearAccountSettings(player->GetSession()->GetAccountId());
        }
    }

    void OnPlayerMapChanged(Player* player) override
    {
        if (!sSmartstone->IsSmartstoneEnabled())
            return;

        if ((!sSmartstone->IsSmartstoneCanUseInBG() && player->InBattleground()) ||
            (!sSmartstone->IsSmartstoneCanUseInArena() && player->InArena()))
        {
            if (sSmartstone->GetCurrentCostume(player))
                ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_COSTUME_REMOVED_BG_ARENA);
            player->DeMorph();
            sSmartstone->SetCurrentCostume(player, 0);
        }

        player->m_Events.AddEventAtOffset([player] {
            if (uint32 currentCostume = sSmartstone->GetCurrentCostume(player))
            {
                SmartstoneCostumeData const& costume = sSmartstone->GetCostumeDataByDisplayId(currentCostume);
                sSmartstone->ApplyCostume(player, costume);
            }

            // Map change reapplies form auras the same way login does;
            // re-stamp druid + shaman form display overrides.
            sSmartstone->ReapplyActiveDruidFormDisplay(player);
            sSmartstone->ReapplyActiveShamanFormDisplay(player);
        }, 1s);
    }
};

// Snap challenge characters back to 1x weekend-xp on login and level-up.
// The smartstone XP-rate menu is already hidden for them, but a rate set
// before they became a challenge character (or by some other path) would
// otherwise persist; this enforces the baseline.
class mod_chromiecraft_smartstone_challenge_xp_playerscript : public PlayerScript
{
public:
    mod_chromiecraft_smartstone_challenge_xp_playerscript() : PlayerScript("mod_chromiecraft_smartstone_challenge_xp_playerscript", {
        PLAYERHOOK_ON_LOGIN,
        PLAYERHOOK_ON_LEVEL_CHANGED
    }) { }

    void OnPlayerLogin(Player* player) override
    {
        ResetRateIfChallenge(player);
    }

    void OnPlayerLevelChanged(Player* player, uint8 /*oldLevel*/) override
    {
        ResetRateIfChallenge(player);
    }

private:
    static void ResetRateIfChallenge(Player* player)
    {
        if (!sSmartstone->IsChallengeXpResetEnabled())
            return;

        if (!Smartstone::IsChallengeCharacter(player))
            return;

        uint32 baseline = EncodeWeekendXpRate(1.0f);
        uint32 currentRate = player->GetPlayerSetting(WEEKEND_XP_SETTING_NS, WEEKEND_XP_SETTING_RATE).value;
        uint32 currentDisable = player->GetPlayerSetting(WEEKEND_XP_SETTING_NS, WEEKEND_XP_SETTING_DISABLE).value;

        // Both slots already at the locked-down baseline — nothing to do.
        if (currentRate == baseline && currentDisable == 1)
            return;

        // Rate slot pinned to 1.0f (cosmetic, in case individual rates are on),
        // disable slot pinned to 1 (the hard short-circuit in GetExperienceRate
        // — guarantees 1x regardless of server-side xpAmount config).
        player->UpdatePlayerSetting(WEEKEND_XP_SETTING_NS, WEEKEND_XP_SETTING_RATE, baseline);
        player->UpdatePlayerSetting(WEEKEND_XP_SETTING_NS, WEEKEND_XP_SETTING_DISABLE, 1);

        // Notice / log only when the player was actually on a non-default,
        // non-1x rate — fresh characters (rate slot still 0) stay quiet.
        if (currentRate != 0 && currentRate != baseline)
        {
            ChatHandler(player->GetSession()).PSendModuleSysMessage(ModName, LANG_MOD_XP_RATE_RESET_NOTICE);

            LOG_INFO("smartstone", "ChallengeXpReset: Reset weekend-xp rate from {}x to 1x for player {} (guid {}, account {}, level {}).",
                DecodeWeekendXpRate(currentRate),
                player->GetName(),
                player->GetGUID().GetCounter(),
                player->GetSession()->GetAccountId(),
                player->GetLevel());
        }
    }
};

// Converts whitelisted items/spells (smartstone_challenge_reclaimable) of a
// dying/deleted challenge character into account-scoped restore tokens, so a
// replacement challenge character can reclaim them (Character > Tokens).
//
// Primary path: the two fatal-death hooks, mirroring the challenge script's
// PLAYER_EVENT_ON_KILLED_BY_CREATURE / PLAYER_EVENT_ON_KILL_PLAYER. The
// script never calls Player::DeleteFromDB (it bans the character and later
// unlinks it with raw SQL), so the deletion hooks below are only a fallback
// for ordinary char-select deletions.
class mod_chromiecraft_smartstone_challenge_reclaim_playerscript : public PlayerScript
{
public:
    mod_chromiecraft_smartstone_challenge_reclaim_playerscript() : PlayerScript("mod_chromiecraft_smartstone_challenge_reclaim_playerscript", {
        PLAYERHOOK_ON_PLAYER_KILLED_BY_CREATURE,
        PLAYERHOOK_ON_PVP_KILL,
        PLAYERHOOK_ON_DELETE_FROM_DB,
        PLAYERHOOK_ON_UNLINK_FROM_DB
    }) { }

    void OnPlayerKilledByCreature(Creature* /*killer*/, Player* killed) override
    {
        GrantReclaimTokensOnDeath(killed);
    }

    void OnPlayerPVPKill(Player* /*killer*/, Player* killed) override
    {
        GrantReclaimTokensOnDeath(killed);
    }

    // Permanent deletion. The hook fires before the surrounding delete
    // transaction commits, so the character's rows are still readable; they
    // all die when it commits, so nothing needs stripping.
    void OnPlayerDeleteFromDB(CharacterDatabaseTransaction /*trans*/, uint32 lowGuid) override
    {
        GrantReclaimTokens(lowGuid, /*stripRows=*/ false);
    }

    // Soft deletion (unlink). Rows survive so the character can be restored;
    // the converted item/spell rows are stripped so a restore cannot
    // duplicate what the tokens grant.
    void OnPlayerUnlinkFromDB(uint32 lowGuid) override
    {
        GrantReclaimTokens(lowGuid, /*stripRows=*/ true);
    }

private:
    // Convert on the live victim at the fatal hit. The challenge flow then
    // bans/kicks and unlinks; the disconnect save persists the destroyed
    // items / removed spells, so a later `.challenge restore` brings the
    // character back without them and the tokens cannot duplicate anything.
    //
    // Duels never kill, and environmental deaths fire neither hook — the
    // challenge script does not delete for those either, so the triggers
    // stay aligned. If a death somehow turns out non-fatal, the character
    // still has the marker aura and can immediately reclaim its own tokens.
    static void GrantReclaimTokensOnDeath(Player* victim)
    {
        if (!victim || !sSmartstone->IsSmartstoneEnabled())
            return;

        if (sSmartstone->ReclaimableItems.empty() && sSmartstone->ReclaimableSpells.empty())
            return;

        // Any marker aura + below 70: on ChromieCraft every enlisted
        // character below the cap is subject to permadeath; past it they
        // keep playing (and IsChallengeCharacter returns false).
        if (!Smartstone::IsChallengeCharacter(victim))
            return;

        uint32 accountId = victim->GetSession()->GetAccountId();
        std::string grantedItems;
        std::string grantedSpells;
        uint32 granted = 0;

        for (auto const& [entry, requireOrigin] : sSmartstone->ReclaimableItems)
        {
            uint32 count = victim->GetItemCount(entry, true);
            if (!count || !sObjectMgr->GetItemTemplate(entry))
                continue;

            // Store-origin entries convert at most the character's logged
            // credit; farmable extra copies die with the character.
            if (requireOrigin)
            {
                count = std::min(count, sSmartstone->GetStoreItemCredit(victim->GetGUID().GetCounter(), entry));
                if (!count)
                    continue;

                sSmartstone->ConsumeStoreItemCredit(victim->GetGUID().GetCounter(), entry);
            }

            sSmartstone->GrantToken(accountId, TOKEN_ITEM_RESTORE, 0, Acore::StringFormat("{}:{}", entry, count));
            victim->DestroyItemCount(entry, count, true, false);
            grantedItems += Acore::StringFormat("{}{}", grantedItems.empty() ? "" : ", ", entry);
            ++granted;
        }

        for (uint32 spellId : sSmartstone->ReclaimableSpells)
        {
            if (!victim->HasSpell(spellId))
                continue;

            sSmartstone->GrantToken(accountId, TOKEN_SPELL_RESTORE, 0, std::to_string(spellId));
            victim->removeSpell(spellId, SPEC_MASK_ALL, false);
            grantedSpells += Acore::StringFormat("{}{}", grantedSpells.empty() ? "" : ", ", spellId);
            ++granted;
        }

        if (!granted)
            return;

        LOG_INFO("smartstone", "ChallengeReclaim: granted {} restore token(s) to account {} on death of character {} (guid {}, items: [{}], spells: [{}]).",
            granted, accountId, victim->GetName(), victim->GetGUID().GetCounter(), grantedItems, grantedSpells);
    }

    static void GrantReclaimTokens(uint32 lowGuid, bool stripRows)
    {
        if (!sSmartstone->IsSmartstoneEnabled())
            return;

        if (sSmartstone->ReclaimableItems.empty() && sSmartstone->ReclaimableSpells.empty())
            return;

        QueryResult charResult = CharacterDatabase.Query(
            "SELECT account, level FROM characters WHERE guid = {}", lowGuid);
        if (!charResult)
            return;

        uint32 accountId = charResult->Fetch()[0].Get<uint32>();
        uint8 level = charResult->Fetch()[1].Get<uint8>();

        // No reclaim safety net at the level cap, mirroring the challenge
        // XP carve-out.
        if (!accountId || level >= 70)
            return;

        // The challenge marker auras are death-persistent, so they are still
        // saved in character_aura when a dead character gets deleted.
        if (!CharacterDatabase.Query(
            "SELECT 1 FROM character_aura WHERE guid = {} AND spell IN (2000100, 2000101, 2000102) LIMIT 1", lowGuid))
            return;

        std::string grantedItems;
        std::string grantedSpells;
        std::string stripItemGuids;
        uint32 granted = 0;

        if (!sSmartstone->ReclaimableItems.empty())
        {
            // character_inventory covers equipped, bags and bank. Mail is
            // deliberately excluded: mailed items survive deletion through
            // the core's mail-return handling. Individual rows (no SUM) so
            // conversion can be capped to whole item rows — the stripped
            // rows then always equal the token amount exactly.
            std::unordered_map<uint32, std::vector<std::pair<uint32, uint32>>> ownedRows;
            if (QueryResult items = CharacterDatabase.Query(
                "SELECT ci.item, ii.itemEntry, ii.count FROM character_inventory ci "
                "JOIN item_instance ii ON ii.guid = ci.item WHERE ci.guid = {} ORDER BY ii.itemEntry, ci.item", lowGuid))
            {
                do
                {
                    Field* fields = items->Fetch();
                    uint32 itemGuid = fields[0].Get<uint32>();
                    uint32 entry = fields[1].Get<uint32>();
                    uint32 count = fields[2].Get<uint32>();

                    if (sSmartstone->ReclaimableItems.count(entry) && sObjectMgr->GetItemTemplate(entry))
                        ownedRows[entry].emplace_back(itemGuid, count);
                } while (items->NextRow());
            }

            for (auto const& [entry, rows] : ownedRows)
            {
                bool requireOrigin = sSmartstone->ReclaimableItems.at(entry);

                uint32 cap = std::numeric_limits<uint32>::max();
                if (requireOrigin)
                {
                    // Store-origin entries convert at most the character's
                    // logged credit; farmable extra copies stay behind.
                    cap = sSmartstone->GetStoreItemCredit(lowGuid, entry);
                    if (!cap)
                        continue;
                }

                uint32 convert = 0;
                for (auto const& [itemGuid, count] : rows)
                {
                    if (convert + count > cap)
                        continue;

                    convert += count;
                    stripItemGuids += Acore::StringFormat("{}{}", stripItemGuids.empty() ? "" : ", ", itemGuid);
                }

                if (!convert)
                    continue;

                if (requireOrigin)
                    sSmartstone->ConsumeStoreItemCredit(lowGuid, entry);

                sSmartstone->GrantToken(accountId, TOKEN_ITEM_RESTORE, 0, Acore::StringFormat("{}:{}", entry, convert));
                grantedItems += Acore::StringFormat("{}{}", grantedItems.empty() ? "" : ", ", entry);
                ++granted;
            }
        }

        if (!sSmartstone->ReclaimableSpells.empty())
        {
            if (QueryResult spells = CharacterDatabase.Query(
                "SELECT spell FROM character_spell WHERE guid = {}", lowGuid))
            {
                do
                {
                    uint32 spellId = spells->Fetch()[0].Get<uint32>();
                    if (!sSmartstone->ReclaimableSpells.count(spellId))
                        continue;

                    sSmartstone->GrantToken(accountId, TOKEN_SPELL_RESTORE, 0, std::to_string(spellId));
                    grantedSpells += Acore::StringFormat("{}{}", grantedSpells.empty() ? "" : ", ", spellId);
                    ++granted;
                } while (spells->NextRow());
            }
        }

        if (!granted)
            return;

        if (stripRows)
        {
            // Synchronous deletes: the unlink statement is queued right after
            // this hook returns, and the rows must be gone before any restore
            // can possibly run.
            if (!stripItemGuids.empty())
                CharacterDatabase.DirectExecute(
                    "DELETE ci, ii FROM character_inventory ci JOIN item_instance ii ON ii.guid = ci.item "
                    "WHERE ci.guid = {} AND ci.item IN ({})", lowGuid, stripItemGuids);

            if (!grantedSpells.empty())
                CharacterDatabase.DirectExecute(
                    "DELETE FROM character_spell WHERE guid = {} AND spell IN ({})", lowGuid, grantedSpells);
        }

        LOG_INFO("smartstone", "ChallengeReclaim: granted {} restore token(s) to account {} for deleted character {} (items: [{}], spells: [{}], stripped: {}).",
            granted, accountId, lowGuid, grantedItems, grantedSpells, stripRows);
    }
};

// Logs items delivered by GM/store mail into smartstone_store_item_log (one
// row per item unit), the credit that caps challenge-reclaim conversion for
// RequireStoreOrigin whitelist entries. All GM-mail items are logged, not
// just currently whitelisted entries, so whitelist additions apply to past
// deliveries too.
class mod_chromiecraft_smartstone_mailscript : public MailScript
{
public:
    mod_chromiecraft_smartstone_mailscript() : MailScript("mod_chromiecraft_smartstone_mailscript") { }

    void OnBeforeMailDraftSendMailTo(MailDraft* mailDraft, MailReceiver const& receiver, MailSender const& sender,
        MailCheckMask& checked, uint32& /*deliver_delay*/, uint32& /*custom_expiration*/,
        bool& /*deleteMailItemsFromDB*/, bool& /*sendMail*/) override
    {
        if (!sSmartstone->IsSmartstoneEnabled())
            return;

        // `.send items` (also the CMS shop's SOAP path) sends MAIL_NORMAL
        // with GM stationery. The COPIED/RETURNED masks filter the core's
        // internal GM-stationery mails (equip-problem returns, refund
        // copies), which carry items the player already owned.
        if (sender.GetMailMessageType() != MAIL_NORMAL || sender.GetStationery() != MAIL_STATIONERY_GM)
            return;

        if (checked & (MAIL_CHECK_MASK_COPIED | MAIL_CHECK_MASK_RETURNED))
            return;

        uint32 receiverGuid = receiver.GetPlayerGUIDLow();
        if (!receiverGuid)
            return;

        for (auto const& [itemGuid, item] : mailDraft->GetItems())
            if (item)
                sSmartstone->LogStoreItems(receiverGuid, item->GetEntry(), item->GetCount(), STORE_ITEM_SOURCE_MAIL);
    }
};

struct npc_smartstone_vehicle : public VehicleAI
{
    npc_smartstone_vehicle(Creature* pCreature) : VehicleAI(pCreature) {}

    void PassengerBoarded(Unit*, int8, bool apply) override
    {
        if (!apply)
        {
            me->SetDisplayId(11686); // prevents nasty falling animation at despawn
            me->DespawnOrUnsummon(1ms);
        }
    }
};

// Rewrites model fields per-observer: when a unit shows a smartstone override
// (costume / druid-shaman form / warlock-pet-feral-spirit) and the observer
// opted out of that category, they're sent the native/canonical id instead.
// Server state is untouched, so other observers still see the override.
// DISPLAYID is core-tracked; SCALE_X is opted in (players only) so resized
// overrides don't leak their size. Minion native scale isn't recoverable, so
// minions get display id plus weapon slots (skin variants can add weapons).
class unit_smartstone_costume_script : public UnitScript
{
public:
    unit_smartstone_costume_script() : UnitScript("unit_smartstone_costume_script", true, {
        UNITHOOK_SHOULD_TRACK_VALUES_UPDATE_POS_BY_INDEX,
        UNITHOOK_ON_PATCH_VALUES_UPDATE
    }) { }

    bool ShouldTrackValuesUpdatePosByIndex(Unit const* unit, uint8 /*updateType*/, uint16 index) override
    {
        if (!sSmartstone->IsDisplayOptOutEnabled())
            return false;

        if (unit->IsPlayer())
            return index == OBJECT_FIELD_SCALE_X;

        // Minion skin variants can carry weapons, sent with the display id.
        return index >= UNIT_VIRTUAL_ITEM_SLOT_ID && index < UNIT_VIRTUAL_ITEM_SLOT_ID + MAX_EQUIPMENT_ITEMS;
    }

    void OnPatchValuesUpdate(Unit const* unit, ByteBuffer& valuesUpdateBuf, BuildValuesCachePosPointers& posPointers, Player* target) override
    {
        auto patchDisplay = [&](uint32 displayId)
        {
            if (posPointers.UnitFieldDisplayPos >= 0)
                valuesUpdateBuf.put(posPointers.UnitFieldDisplayPos, uint32(displayId));
        };
        auto patchScaleToDefault = [&]()
        {
            auto scaleIt = posPointers.other.find(OBJECT_FIELD_SCALE_X);
            if (scaleIt != posPointers.other.end())
                valuesUpdateBuf.put<float>(scaleIt->second, 1.0f);
        };

        // Display id isn't in this update (most ticks: health/power/auras),
        // so there's nothing to substitute. Keeps the hot path to one compare;
        // overrides co-send scale with the display id, so nothing is missed.
        if (posPointers.UnitFieldDisplayPos < 0 || !sSmartstone->IsDisplayOptOutEnabled())
            return;

        if (unit->IsPlayer())
        {
            Player* wearer = const_cast<Player*>(unit->ToPlayer());

            // Costume: substitute only while the costume is the live model,
            // so polymorph / GM transforms are left alone.
            uint32 costumeDisplay = wearer->GetPlayerSetting(CostumeMiscNamespace, SETTING_CURR_COSTUME).value;
            if (costumeDisplay && wearer->GetDisplayId() == costumeDisplay)
            {
                if (target->GetPlayerSetting(CostumeMiscNamespace, SETTING_HIDE_COSTUMES).value)
                {
                    patchDisplay(wearer->GetNativeDisplayId());
                    patchScaleToDefault();
                }
                return; // costumed players aren't also showing a form perk
            }

            // Form perk or Polymorph skin: check the opt-out first, so the
            // model lookups only run for observers who hide forms.
            if (target->GetPlayerSetting(CostumeMiscNamespace, SETTING_HIDE_FORMS).value)
            {
                uint32 canonicalModel = 0;
                if (sSmartstone->GetActiveFormPerkSubstitute(wearer, canonicalModel)
                    || sSmartstone->GetActivePolymorphPerkSubstitute(wearer, canonicalModel))
                {
                    patchDisplay(canonicalModel);
                    patchScaleToDefault();
                }
            }
            return;
        }

        // Minion perk (warlock pet / feral spirit) — a separate creature.
        if (Creature const* creatureConst = unit->ToCreature())
        {
            Creature* creature = const_cast<Creature*>(creatureConst);

            uint32 sheepModel = 0;
            if (target->GetPlayerSetting(CostumeMiscNamespace, SETTING_HIDE_FORMS).value
                && sSmartstone->GetActivePolymorphPerkSubstitute(creature, sheepModel))
            {
                patchDisplay(sheepModel);
                return;
            }

            uint32 nativeDisplay = 0;
            if (sSmartstone->GetActiveMinionPerkSubstitute(creature, nativeDisplay)
                && target->GetPlayerSetting(CostumeMiscNamespace, SETTING_HIDE_MINIONS).value)
            {
                patchDisplay(nativeDisplay);

                // Show the minion's own gear (template equipment id 1) instead of a variant's weapons.
                int8 equipmentId = 1;
                EquipmentInfo const* gear = sObjectMgr->GetEquipmentInfo(creature->GetEntry(), equipmentId);
                for (uint8 slot = 0; slot < MAX_EQUIPMENT_ITEMS; ++slot)
                {
                    auto pos = posPointers.other.find(UNIT_VIRTUAL_ITEM_SLOT_ID + slot);
                    if (pos != posPointers.other.end())
                        valuesUpdateBuf.put(pos->second, uint32(gear ? gear->ItemEntry[slot] : 0));
                }
            }
        }
    }
};

void Addmod_cc_smartstoneScripts()
{
    new item_chromiecraft_smartstone();
    new mod_chromiecraft_smartstone_worldscript();
    new mod_chromiecraft_smartstone_playerscript();
    new mod_chromiecraft_smartstone_challenge_xp_playerscript();
    new mod_chromiecraft_smartstone_challenge_reclaim_playerscript();
    new mod_chromiecraft_smartstone_mailscript();
    new unit_smartstone_costume_script();
    RegisterCreatureAI(npc_smartstone_vehicle);
}

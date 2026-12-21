/*
 * Configurable glyph slot unlock levels for AzerothCore 3.3.5a.
 * License: MIT (see LICENSE).
 *
 * Bit/slot mapping matches Player::InitGlyphsForLevel in AzerothCore:
 *  slot 0/bit 0 (major 1) at 15; slot 1/bit 1 (minor 1) at 15;
 *  slot 3/bit 3 (major 2) at 30; slot 2/bit 2 (minor 2) at 50;
 *  slot 4/bit 4 (minor 3) at 70; slot 5/bit 5 (major 3) at 80.
 *
 * The core also enforces those vanilla levels inside Spell::EffectApplyGlyph,
 * independently of PLAYER_GLYPHS_ENABLED. A slot unlocked earlier by this
 * module therefore appears open in the client, but the core rejects the glyph
 * spell after the item has already been consumed. The item-use hook below
 * takes over only for glyph uses that need this module's rules.
 */

#include "Config.h"
#include "DBCStores.h"
#include "Log.h"
#include "Player.h"
#include "ScriptMgr.h"

#include "Item.h"
#include "ItemTemplate.h"
#include "SharedDefines.h"
#include "Spell.h"
#include "SpellDefines.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "WorldSession.h"

#include <array>
#include <cstdint>

namespace GlyphUnlocks
{
namespace
{
    constexpr uint32 SLOT_COUNT = 6;

    // These keys deliberately match physical glyph slot indices (bits 0..5).
    constexpr std::array<char const*, SLOT_COUNT> LEVEL_KEYS = {{
        "GlyphUnlocks.Major1.Level", // bit 0
        "GlyphUnlocks.Minor1.Level", // bit 1
        "GlyphUnlocks.Minor2.Level", // bit 2
        "GlyphUnlocks.Major2.Level", // bit 3
        "GlyphUnlocks.Minor3.Level", // bit 4
        "GlyphUnlocks.Major3.Level"  // bit 5
    }};
    constexpr std::array<uint32, SLOT_COUNT> DEFAULT_LEVELS = {{15, 15, 50, 30, 70, 80}};

    bool enabled = true;
    bool clearLockedGlyphs = true;
    std::array<uint32, SLOT_COUNT> unlockLevels = DEFAULT_LEVELS;

    void Load()
    {
        enabled = sConfigMgr->GetOption<bool>("GlyphUnlocks.Enable", true);
        clearLockedGlyphs = sConfigMgr->GetOption<bool>("GlyphUnlocks.ClearLockedGlyphs", true);
        for (uint32 i = 0; i < unlockLevels.size(); ++i)
        {
            uint32 level = sConfigMgr->GetOption<uint32>(LEVEL_KEYS[i], DEFAULT_LEVELS[i]);
            if (level < 1 || level > 255)
            {
                LOG_ERROR("module", "GlyphUnlocks: invalid {}={} (valid 1..255). Defaulting to {}.",
                    LEVEL_KEYS[i], level, DEFAULT_LEVELS[i]);
                level = DEFAULT_LEVELS[i];
            }
            unlockLevels[i] = level;
        }
        LOG_INFO("module", "GlyphUnlocks: enabled={}, clear locked glyphs={}", enabled, clearLockedGlyphs);
    }

    uint32 EnabledMask(uint32 level)
    {
        uint32 mask = 0;
        for (uint32 i = 0; i < unlockLevels.size(); ++i)
            if (level >= unlockLevels[i])
                mask |= (uint32(1) << i);
        return mask;
    }

    void RemoveTriggeredGlyphAuras(Player* player, uint32 glyphSpellId)
    {
        auto& ownedAuras = player->GetOwnedAuras();
        for (auto iter = ownedAuras.begin(); iter != ownedAuras.end();)
        {
            if (SpellInfo const* triggeredByAuraSpellInfo = iter->second->GetTriggeredByAuraSpellInfo())
            {
                if (triggeredByAuraSpellInfo->Id == glyphSpellId)
                {
                    player->RemoveOwnedAura(iter);
                    continue;
                }
            }
            ++iter;
        }
    }

    void RemoveGlyphAura(Player* player, uint32 glyphSpellId, bool sendUnlearn)
    {
        player->RemoveAurasDueToSpell(glyphSpellId);
        RemoveTriggeredGlyphAuras(player, glyphSpellId);
        if (sendUnlearn)
            player->SendLearnPacket(glyphSpellId, false);
    }

    bool FindGlyphUse(ItemTemplate const* proto, SpellInfo const*& glyphSpell, uint32& glyphId)
    {
        for (uint8 i = 0; i < MAX_ITEM_PROTO_SPELLS; ++i)
        {
            _Spell const& itemSpell = proto->Spells[i];
            if (!itemSpell.SpellId || itemSpell.SpellTrigger != ITEM_SPELLTRIGGER_ON_USE)
                continue;

            SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(static_cast<uint32>(itemSpell.SpellId));
            if (!spellInfo)
                continue;

            for (uint8 eff = 0; eff < MAX_SPELL_EFFECTS; ++eff)
            {
                if (spellInfo->Effects[eff].Effect == static_cast<uint32>(SPELL_EFFECT_APPLY_GLYPH))
                {
                    glyphSpell = spellInfo;
                    glyphId = static_cast<uint32>(spellInfo->Effects[eff].MiscValue);
                    return true;
                }
            }
        }
        return false;
    }

    bool ApplyGlyph(Player* player, uint8 slot, uint32 glyphId, SpellInfo const* itemSpell, uint8 castCount)
    {
        if (!glyphId)
        {
            Spell::SendCastResult(player, itemSpell, castCount, SPELL_FAILED_INVALID_GLYPH);
            return false;
        }

        GlyphPropertiesEntry const* glyphEntry = sGlyphPropertiesStore.LookupEntry(glyphId);
        if (!glyphEntry)
        {
            Spell::SendCastResult(player, itemSpell, castCount, SPELL_FAILED_INVALID_GLYPH);
            return false;
        }

        if (player->HasAura(glyphEntry->SpellId))
        {
            Spell::SendCastResult(player, itemSpell, castCount, SPELL_FAILED_UNIQUE_GLYPH);
            return false;
        }

        if (GlyphSlotEntry const* slotEntry = sGlyphSlotStore.LookupEntry(player->GetGlyphSlot(slot)))
        {
            if (glyphEntry->TypeFlags != slotEntry->TypeFlags)
            {
                Spell::SendCastResult(player, itemSpell, castCount, SPELL_FAILED_INVALID_GLYPH);
                return false;
            }
        }

        // Mirror Spell::EffectApplyGlyph's replacement flow.
        if (uint32 oldGlyph = player->GetGlyph(slot))
        {
            if (GlyphPropertiesEntry const* oldGlyphEntry = sGlyphPropertiesStore.LookupEntry(oldGlyph))
                RemoveGlyphAura(player, oldGlyphEntry->SpellId, true);
        }

        player->SendLearnPacket(glyphEntry->SpellId, true);
        player->CastSpell(player, glyphEntry->SpellId,
            TriggerCastFlags(TRIGGERED_FULL_MASK & ~(TRIGGERED_IGNORE_SHAPESHIFT | TRIGGERED_IGNORE_CASTER_AURASTATE)));
        player->SetGlyph(slot, glyphId, !player->GetSession()->PlayerLoading());
        player->SendTalentsInfoData(false);
        return true;
    }

    bool OnCanCastItemUseSpell(Player* player, Item* item, uint8 castCount, uint32 glyphIndex)
    {
        if (!enabled || !player || !item)
            return true;

        ItemTemplate const* proto = item->GetTemplate();
        if (!proto)
            return true;

        SpellInfo const* glyphSpell = nullptr;
        uint32 glyphId = 0;
        if (!FindGlyphUse(proto, glyphSpell, glyphId))
            return true; // Not a glyph item: leave normal item use untouched.

        if (glyphIndex >= unlockLevels.size())
        {
            Spell::SendCastResult(player, glyphSpell, castCount, SPELL_FAILED_INVALID_GLYPH);
            return false;
        }

        uint32 const slotBit = uint32(1) << glyphIndex;
        bool const maskUnlocked = (player->GetUInt32Value(PLAYER_GLYPHS_ENABLED) & slotBit) != 0;
        // Enforce the current configuration too, even if a reload changed the
        // level while the player's visible mask is still awaiting a refresh.
        if (!maskUnlocked || player->GetLevel() < unlockLevels[glyphIndex])
        {
            Spell::SendCastResult(player, glyphSpell, castCount, SPELL_FAILED_GLYPH_SOCKET_LOCKED);
            return false;
        }

        // At or above the vanilla threshold the core's EffectApplyGlyph works
        // normally, so keep the normal cast/consume flow in that case.
        if (player->GetLevel() >= DEFAULT_LEVELS[glyphIndex])
            return true;

        if (!ApplyGlyph(player, static_cast<uint8>(glyphIndex), glyphId, glyphSpell, castCount))
            return false;

        uint32 count = 1;
        player->DestroyItemCount(item, count, true);
        // The item's cast was stopped before the core created its Spell object.
        // Clear the client's pending cast silently so it cannot remain orphaned.
        Spell::SendCastResult(player, glyphSpell, castCount, SPELL_FAILED_DONT_REPORT);
        return false;
    }

    void Apply(Player* player)
    {
        if (!enabled)
            return; // The core manages the normal glyph mask in this mode.

        uint32 mask = EnabledMask(player->GetLevel());
        if (clearLockedGlyphs)
        {
            // Discard glyphs that are no longer legal after a stricter level config,
            // including the matching aura on the ACTIVE spec. Inactive spec glyphs
            // are verified upon switching to that spec (see hook below).
            for (uint8 slot = 0; slot < SLOT_COUNT; ++slot)
            {
                if ((mask & (uint32(1) << slot)) || !player->GetGlyph(slot))
                    continue;

                uint32 glyph = player->GetGlyph(slot);
                if (GlyphPropertiesEntry const* entry = sGlyphPropertiesStore.LookupEntry(glyph))
                    RemoveGlyphAura(player, entry->SpellId, false);

                player->SetGlyph(slot, 0, true);
            }
        }
        // Do this after vanilla initialization on login/level change.
        player->SetUInt32Value(PLAYER_GLYPHS_ENABLED, mask);
    }
}

class GlyphUnlocksWorldScript final : public WorldScript
{
public:
    GlyphUnlocksWorldScript() : WorldScript("GlyphUnlocksWorldScript", {WORLDHOOK_ON_AFTER_CONFIG_LOAD}) { }
    void OnAfterConfigLoad(bool /*reload*/) override { Load(); }
};

class GlyphUnlocksPlayerScript final : public PlayerScript
{
public:
    GlyphUnlocksPlayerScript() : PlayerScript("GlyphUnlocksPlayerScript", {
        PLAYERHOOK_ON_LOGIN, PLAYERHOOK_ON_LEVEL_CHANGED, PLAYERHOOK_ON_AFTER_SPEC_SLOT_CHANGED,
        PLAYERHOOK_CAN_CAST_ITEM_USE_SPELL
    }) { }

    void OnPlayerLogin(Player* player) override { Apply(player); }
    void OnPlayerLevelChanged(Player* player, uint8 /*oldLevel*/) override { Apply(player); }
    void OnPlayerAfterSpecSlotChanged(Player* player, uint8 /*newSlot*/) override { Apply(player); }
    bool OnPlayerCanCastItemUseSpell(Player* player, Item* item, SpellCastTargets const& /*targets*/,
        uint8 castCount, uint32 glyphIndex) override
    {
        return OnCanCastItemUseSpell(player, item, castCount, glyphIndex);
    }
};
}

void AddGlyphUnlocksScripts()
{
    new GlyphUnlocks::GlyphUnlocksWorldScript();
    new GlyphUnlocks::GlyphUnlocksPlayerScript();
}

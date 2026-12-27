// Forefront-style holsters: render snapshot of the carried items and their world
// placement. Input handling lives in ProcessInput (vr_process_input.inl).

namespace
{
    l4d2vr_holster::ItemShape HolsterShapeForWeaponId(int weaponId)
    {
        return l4d2vr_holster::ItemShapeForWeaponId(weaponId);
    }

    int HolsterReadWeaponId(void* weapon)
    {
        if (!weapon)
            return 0;
        __try
        {
            return static_cast<int>(reinterpret_cast<C_WeaponCSBase*>(weapon)->GetWeaponID());
        }
        __except (l4d2vr_frame_perf::CountFault())
        {
            return 0;
        }
    }

    int HolsterFindClientEntityIndex(Game* game, const void* entity)
    {
        if (!game || !game->m_ClientEntityList || !entity)
            return -1;
        __try
        {
            const int highest = (std::min)(game->m_ClientEntityList->GetHighestEntityIndex(), 4096);
            for (int i = 1; i <= highest; ++i)
            {
                if (game->m_ClientEntityList->GetClientEntity(i) == entity)
                    return i;
            }
        }
        __except (l4d2vr_frame_perf::CountFault())
        {
        }
        return -1;
    }

    void* HolsterReadRenderable(void* weapon)
    {
        if (!weapon)
            return nullptr;
        __try
        {
            return reinterpret_cast<C_BaseEntity*>(weapon)->GetClientRenderable();
        }
        __except (l4d2vr_frame_perf::CountFault())
        {
            return nullptr;
        }
    }
}

void VR::UpdateHolsterRenderSnapshot(C_BasePlayer* localPlayer, int activeSlot)
{
    HolsterRenderSnapshot snapshot{};
    if (localPlayer && m_HolsterItemsVisible && m_Game)
    {
        const int highlight = m_HolsterHighlightSlot.load(std::memory_order_acquire);
        const bool slung = ChestSlingActive();
        for (int slot = 0; slot < l4d2vr_holster::kZoneCount; ++slot)
        {
            // The active item is in the hand, unless it is stowed (both hands
            // empty: it hangs on the sling or in its holster).
            if (slot == activeSlot && !slung)
                continue;
            void* const weapon = localPlayer->Weapon_GetSlot(slot);
            if (!weapon)
            {
                m_HolsterEntityIndexCacheKey[slot] = nullptr;
                continue;
            }
            void* const renderable = HolsterReadRenderable(weapon);
            if (!renderable)
                continue;
            // Resolving an entity index scans the entity list, so do it only when
            // the slot's item changes.
            if (m_HolsterEntityIndexCacheKey[slot] != weapon)
            {
                m_HolsterEntityIndexCacheKey[slot] = weapon;
                m_HolsterEntityIndexCache[slot] = HolsterFindClientEntityIndex(m_Game, weapon);
            }
            HolsterRenderItem& item = snapshot.items[snapshot.count++];
            item.renderable = renderable;
            item.entityIndex = m_HolsterEntityIndexCache[slot];
            item.slot = slot;
            item.weaponId = HolsterReadWeaponId(weapon);
            item.shape = HolsterShapeForWeaponId(item.weaponId);
            item.highlighted = slot == highlight;
            item.sling = slot == activeSlot && slung;
        }
    }

    std::lock_guard<std::mutex> lock(m_HolsterRenderMutex);
    snapshot.serial = m_HolsterRenderSnapshot.serial + 1u;
    m_HolsterRenderSnapshot = snapshot;
}

bool VR::GetHolsterRenderSnapshot(HolsterRenderSnapshot& out) const
{
    std::lock_guard<std::mutex> lock(m_HolsterRenderMutex);
    out = m_HolsterRenderSnapshot;
    return out.count > 0;
}

bool VR::BuildHolsterItemWorld(const HolsterRenderItem& item, l4d2vr_holster::ItemPose& pose) const
{
    pose = {};
    if (item.slot < 0 || item.slot >= l4d2vr_holster::kZoneCount)
        return false;
    l4d2vr_holster::BodyFrame frame{};
    if (!GetHolsterBodyFrame(frame))
        return false;
    // A stowed active weapon (item.sling) hangs in its own holster like the
    // others: slot1 is the chest sling.
    pose = l4d2vr_holster::BuildItemPose(frame, m_HolsterLayout,
        static_cast<l4d2vr_holster::Zone>(item.slot), item.shape);
    if (m_SelfTestEnabled && m_SelfTestBackPreviewMeters > 0.0f &&
        l4d2vr_holster::IsBackZone(m_HolsterLayout, static_cast<l4d2vr_holster::Zone>(item.slot)))
        pose.origin += frame.forward * (m_SelfTestBackPreviewMeters * frame.unitsPerMeter);
    if (m_SelfTestEnabled && m_SelfTestAllPreviewMeters > 0.0f)
        pose.origin += frame.forward * (m_SelfTestAllPreviewMeters * frame.unitsPerMeter);
    return pose.valid;
}

// One line per grip press: the hand in the body frame (metres from the level
// head: forward, toward the dominant side, up), the nearest zone, and the frame
// yaw against the head yaw, so real reaches can be compared with the layout.
void VR::LogHolsterGripPress(bool leftHand, const l4d2vr_holster::BodyFrame* frame, const Vector& hand, bool ready,
    int zone, int activeSlot) const
{
    if (!frame || !frame->valid)
    {
        Game::logMsg("[VR][Holster] grip pressed (%s): ready=%d no body frame", leftHand ? "left" : "right", ready ? 1 : 0);
        return;
    }
    const Vector local = l4d2vr_holster::ToLocal(*frame, hand);
    int nearest = -1;
    float nearestDistance = 1.0e9f, nearestMargin = 1.0e9f;
    for (int i = 0; i < l4d2vr_holster::kZoneCount; ++i)
    {
        const auto zoneId = static_cast<l4d2vr_holster::Zone>(i);
        float d = 0.0f;
        l4d2vr_holster::HandFitsZone(*frame, m_HolsterLayout, zoneId, hand, d);
        const float margin = d - l4d2vr_holster::ZoneReachMeters(m_HolsterLayout, zoneId);
        if (margin < nearestMargin)
        {
            nearestMargin = margin;
            nearestDistance = d;
            nearest = i;
        }
    }
    const float frameYaw = std::atan2(frame->forward.y, frame->forward.x) * 180.0f / l4d2vr_holster::kPi;
    const float pitch = std::asin(std::clamp(m_HmdForward.z, -1.0f, 1.0f)) * 180.0f / l4d2vr_holster::kPi;
    // nearest = the zone the hand came closest to reaching: distance from the
    // hand centre to its geometry against the reach that counts.
    Game::logMsg("[VR][Holster] grip pressed (%s): ready=%d zone=%d hand=(fwd %+.2f, dom %+.2f, up %+.2f) m from the head, nearest=slot%d %.2f m (reach %.2f) frameYaw=%.0f headYaw=%.0f (off %+.0f) pitch=%.0f active=slot%d",
        leftHand ? "left" : "right", ready ? 1 : 0, zone, local.x, local.y, local.z, nearest + 1, nearestDistance,
        nearest >= 0 ? l4d2vr_holster::ZoneReachMeters(m_HolsterLayout, static_cast<l4d2vr_holster::Zone>(nearest)) : 0.0f,
        frameYaw,
        m_BodyInventoryHeadYaw, l4d2vr_interaction::WrapYaw(m_BodyInventoryHeadYaw - frameYaw), pitch, activeSlot + 1);
}

// 2.0.9: the items hanging on the body this frame, with their holster shapes:
// every carried item except the one in the hand (a stowed active item hangs
// at its holster or on the sling). A hand grabs them anywhere on that body.
void VR::RefreshHolsterBodyItems(C_BasePlayer* localPlayer)
{
    l4d2vr_holster::BodyItems items{};
    if (localPlayer)
    {
        C_BaseCombatWeapon* const active = localPlayer->GetActiveWeapon();
        const int stowed = StowedSlot();
        for (int slot = 0; slot < l4d2vr_holster::kZoneCount; ++slot)
        {
            void* const weapon = localPlayer->Weapon_GetSlot(slot);
            if (!weapon)
                continue;
            if (weapon == static_cast<void*>(active) && stowed != slot)
                continue;
            items.mask |= 1u << slot;
            items.shape[slot] = HolsterShapeForWeaponId(HolsterReadWeaponId(weapon));
        }
    }
    m_HolsterBodyItems = items;
}

void VR::HolsterTakePutHaptic(bool physicalLeft, float durationSeconds, float frequency, float amplitude)
{
    // 2.0.14 (pavlov layout, Physical): Pavlov's AmmoGrab pattern (0.39, 0.20,
    // 0, 0.20 at 100 ms steps) on holster get and put.
    if (m_HolsterLayout.pavlovHips && PhysicalGameplayActive())
        PlayPavlovHaptic(physicalLeft, l4d2vr_pavlov_feel::Effect::AmmoGrab);
    else
        TriggerPhysicalHandHapticPulse(physicalLeft, durationSeconds, frequency, amplitude, 2);
}

void VR::PlayHolsterFailureFeedback(const char* why)
{
    // 2.0.14 (pavlov layout, Physical): Pavlov PutFailureSound + AmmoGrab.
    // 2.0.15 (s15 F8): every layout in Physical gets a cue (the forefront
    // layout a short double tick), so a refused put-away is felt, not only logged.
    if (!PhysicalGameplayActive())
        return;
    if (m_HolsterLayout.pavlovHips)
    {
        TryPlayKillSoundSpec(std::string("game:") + l4d2vr_pavlov_feel::kHolsterFailureSound, 0.6f, nullptr, false);
        PlayPavlovHaptic(IsGameplayHandLeftPhysical(false), l4d2vr_pavlov_feel::Effect::AmmoGrab);
    }
    else
    {
        TriggerPhysicalHandHapticPulse(IsGameplayHandLeftPhysical(false), 0.02f, 80.0f, 0.35f, 2);
    }
    Game::logMsg("[VR][Holster] put-away refused: %s (the item stays in the hand)",
        why ? why : "another holster is under the hand");
}

bool VR::GrabHoverUpdate(bool physicalLeft, l4d2vr_grab_hover::Source source, int key, float overMeters, bool handFree)
{
    const int src = static_cast<int>(source);
    if (src < 0 || src >= l4d2vr_grab_hover::kSourceCount)
        return false;
    const int hand = physicalLeft ? 0 : 1;
    l4d2vr_grab_hover::Settings settings{};
    settings.enabled = m_GrabHoverHapticEnabled;
    settings.amplitude = m_GrabHoverHapticAmplitude;
    settings.durationSeconds = m_GrabHoverHapticDurationMs * 0.001f;
    const std::uint64_t nowMs = GetTickCount64();
    const bool due = m_GrabHoverLatch[hand][src].Update(key, overMeters, handFree, nowMs, settings);
    if (!due || !settings.enabled || !(settings.amplitude > 0.0f) || !(settings.durationSeconds > 0.0f))
        return false;
    if (!m_GrabHoverGate[hand].Allow(nowMs, settings))
        return false;
    // 2.0.14 (pavlov layout, Physical): Pavlov's selection tick (the 50 ms
    // GenericHaptic double tick) on a holstered item.
    if (source == l4d2vr_grab_hover::Source::Holster && m_HolsterLayout.pavlovHips && PhysicalGameplayActive())
        PlayPavlovHaptic(physicalLeft, l4d2vr_pavlov_feel::Effect::GenericTick);
    else
        TriggerPhysicalHandHapticPulse(physicalLeft, settings.durationSeconds, settings.frequency, settings.amplitude, 1);
    ++m_GrabHoverPulseCount;
    return true;
}

int VR::GrabHoverLatchedKey(bool physicalLeft, l4d2vr_grab_hover::Source source) const
{
    const int src = static_cast<int>(source);
    if (src < 0 || src >= l4d2vr_grab_hover::kSourceCount)
        return 0;
    return m_GrabHoverLatch[physicalLeft ? 0 : 1][src].Key();
}

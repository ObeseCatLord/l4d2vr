void VR::SendCustomActionTransition(const l4d2vr_input::HeldTarget& target, bool down)
{
    if (target.kind == l4d2vr_input::HeldTarget::Kind::VirtualKey)
    {
        if (down)
            SendVirtualKeyDown(target.virtualKey);
        else
            SendVirtualKeyUp(target.virtualKey);
    }
    else if (target.kind == l4d2vr_input::HeldTarget::Kind::Command && m_Game)
    {
        const auto& command = down ? target.pressCommand : target.releaseCommand;
        if (!command.empty())
            m_Game->ClientCmd_Unrestricted(command.c_str());
    }
}

void VR::ReleaseCustomActionInputs()
{
    m_CustomActionInputs.ReleaseAll([&](const l4d2vr_input::HeldTarget& target, bool down)
        { SendCustomActionTransition(target, down); });
    m_CustomWalkHeld = false;
}

void VR::ProcessInput()
{
    uint32_t weaponGripInputState = 0u;
    struct GripInputPublication
    {
        std::atomic<uint32_t>& destination;
        uint32_t& value;
        ~GripInputPublication()
        {
            l4d2vr_input::GripSample::Publish(destination, value);
        }
    } gripInputPublication{ m_WeaponGripInputState, weaponGripInputState };
    uint32_t dualTriggerState = 0u;
    struct DualTriggerPublication
    {
        std::atomic<uint32_t>& destination;
        uint32_t& value;
        ~DualTriggerPublication() { destination.store(value, std::memory_order_release); }
    } dualTriggerPublication{ m_DualPistolTriggerState, dualTriggerState };
    uint32_t nativeDualReloadState = 0u;
    DualTriggerPublication nativeDualReloadPublication{ m_DualPistolNativeReloadState, nativeDualReloadState };
    uint32_t pistolOffhandGripState = 0u;
    GripInputPublication pistolGripPublication{ m_PistolOffhandGripState, pistolOffhandGripState };
    uint32_t magazineGripInputState = 0u;
    GripInputPublication magazineGripPublication{ m_MagazineGripInputState, magazineGripInputState };
    m_PistolUseLeft.store(false, std::memory_order_release);
    m_MagazineReleaseJustPressed = false;
    UpdateBodyInventoryPose();
    UpdateDroppedMagazines();
    UpdateHandThrowTracking();
    if (!m_IsVREnabled)
    {
        ForgetStaleStowedWeapon(nullptr, true);
        m_LeftHandPistolActive.store(false, std::memory_order_release);
        ReleaseCustomActionInputs();
        if (m_MagazineInteractionSession.Observe(false, 0u, 0u, 0, 0u))
            ResetMagazineInteractionSession();
        UpdateDualPistolReload(nullptr, false, DualReloadButtons{});
        m_DualPistolsActive.store(false, std::memory_order_release);
        if (m_ObjectPullPhase != ObjectPullClientPhase::Idle ||
            m_ObjectPullDesiredWireCommand != kObjectPullWireNone)
        {
            ResetObjectPullInput(false);
        }
        m_ObjectPullActionDownPrev = false;
        m_ObjectPullCatchActionSuppressMask = 0;
        return;
    }

    // Resolve weapon ownership before unavailable-frame settlement. This state
    // depends on the live player/weapon, not on controller action availability.
    C_BasePlayer* localPlayer = nullptr;
    if (m_Game && m_Game->m_EngineClient && m_Game->m_EngineClient->IsInGame())
    {
        const int playerIndex = m_Game->m_EngineClient->GetLocalPlayer();
        if (playerIndex > 0)
            localPlayer = static_cast<C_BasePlayer*>(m_Game->GetClientEntity(playerIndex));
    }
    bool isObserverOrIdle = false;
    if (localPlayer)
    {
        const unsigned char* base = reinterpret_cast<const unsigned char*>(localPlayer);
        int teamNum = 0, obsMode = 0;
        unsigned char lifeState = 0xFF;
        isObserverOrIdle = !SafeReadInt(base, kTeamNumOffset, teamNum) ||
            !SafeReadU8(base, kLifeStateOffset, lifeState) ||
            !SafeReadInt(base, kObserverModeOffset, obsMode) ||
            teamNum == 1 || lifeState != 0 || obsMode != 0;
    }
    ForgetStaleStowedWeapon(localPlayer, isObserverOrIdle);
    const bool nativeDualPistols = localPlayer && !isObserverOrIdle &&
        m_Game->IsDualPistolWeapon(reinterpret_cast<C_WeaponCSBase*>(localPlayer->GetActiveWeapon()));
    const bool nativePistol = localPlayer && !isObserverOrIdle && localPlayer->GetActiveWeapon() &&
        reinterpret_cast<C_WeaponCSBase*>(localPlayer->GetActiveWeapon())->GetWeaponID() == C_WeaponCSBase::WeaponID::PISTOL;
    const bool leftHeldPistol = m_DualPistolsIndependentHandsEnabled && !m_MouseModeEnabled &&
        nativePistol && !nativeDualPistols && m_PistolOwnershipMask.load(std::memory_order_acquire) == 2u;
    m_LeftHandPistolActive.store(leftHeldPistol, std::memory_order_release);
    const bool dualPistolsActive = m_DualPistolsIndependentHandsEnabled && !m_MouseModeEnabled && nativeDualPistols &&
        (m_ServerPhysicalInteractionVersion.load(std::memory_order_acquire) == 1u || m_DualPistolsAkimboOnAnyServer);
    m_DualPistolsActive.store(dualPistolsActive, std::memory_order_release);

    if (m_InGameVguiMouseDown && m_Game && m_Game->m_VguiInput)
    {
        m_Game->m_VguiInput->InternalMouseReleased(ButtonCode_t::MOUSE_LEFT);
        m_InGameVguiMouseDown = false;
    }

    // Recomputed every frame from CustomAction bindings.
    m_CustomWalkHeld = false;
    m_ScopeFovAdjustSuppressWalk = false;
    m_ScopeFovAdjustingThisFrame = false;

    l4d2vr_backend::Overlay()->SetOverlayFlag(m_HUDTopHandle, vr::VROverlayFlags_MakeOverlaysInteractiveIfVisible, false);
    for (vr::VROverlayHandle_t& overlay : m_HUDBottomHandles)
        l4d2vr_backend::Overlay()->SetOverlayFlag(overlay, vr::VROverlayFlags_MakeOverlaysInteractiveIfVisible, false);

    typedef std::chrono::duration<float, std::milli> duration;
    auto currentTime = std::chrono::steady_clock::now();
    if (m_PrevFrameTime.time_since_epoch().count() == 0)
    {
        m_PrevFrameTime = currentTime;
    }
    duration elapsed = currentTime - m_PrevFrameTime;
    float deltaTime = elapsed.count();
    m_PrevFrameTime = currentTime;
    m_LastFrameDuration = std::clamp(deltaTime * 0.001f, 0.0f, 0.25f);


    if (m_SuppressPlayerInput || !IsInputActionFrameAvailable())
    {
        ReleaseCustomActionInputs();
        // If some automation temporarily suppresses player input, ensure we don't leave
        // +attack/+attack2 stuck (we used to spam "-attack" every frame; now we edge-trigger).
        if (m_PrimaryAttackCmdOwned)
        {
            m_Game->ClientCmd_Unrestricted("-attack");
            m_PrimaryAttackCmdOwned = false;
        }
        if (m_SecondaryAttackCmdOwned)
        {
            m_Game->ClientCmd_Unrestricted("-attack2");
            m_SecondaryAttackCmdOwned = false;
        }
        if (m_JumpCmdOwned)
        {
            m_Game->ClientCmd_Unrestricted("-jump");
            m_JumpCmdOwned = false;
        }
        if (m_UseCmdOwned)
        {
            m_Game->ClientCmd_Unrestricted("-use");
            m_UseCmdOwned = false;
        }
        m_ServerUseControllerAimActive = false;
        m_ServerUseControllerAimUntil = {};
        if (m_ReloadCmdOwned)
        {
            m_Game->ClientCmd_Unrestricted("-reload");
            m_ReloadCmdOwned = false;
        }
        if (m_DuckCmdOwned)
        {
            m_Game->ClientCmd_Unrestricted("-duck");
            m_DuckCmdOwned = false;
        }
        if (m_SpeechToTextCaptureActive)
        {
            EndSpeechToTextCapture(false);
        }
        if (m_VoiceRecordCmdOwned || m_AutoVoiceRecordRequested || m_SpeechVoiceBroadcastActive)
        {
            StopVoiceRecordCommandNow();
        }
        m_PrimaryAttackDown = false;
        m_MagazineInteractionThumbIndexCurlDownPrev = false;
        m_MagazineInteractionThreeFingerCurlDownPrev = false;
        if (m_SuppressPlayerInput)
        {
            (void)UpdateMagazineInteraction(nullptr, false, false, false, false, false);
            CancelMagazineInteractionManual();
            UpdateDualPistolReload(nullptr, false, DualReloadButtons{});
        }
        else
        {
            // A transient input failure cannot cancel an ammo request already
            // submitted to the game/server or clear the required chamber cycle.
            (void)UpdateMagazineInteraction(localPlayer, false, false, false, false, false);
            m_JumpGestureHoldUntil = {};
            m_ReloadGestureHoldUntil = {};
            m_SecondaryAttackGestureHoldUntil = {};
        }
        CancelTeleportTargeting();
        if (m_ObjectPullPhase != ObjectPullClientPhase::Idle)
            ResetObjectPullInput(true);
        return;
    }

    vr::InputDigitalActionData_t teleportActionData{};
    const bool teleportActionValid = GetDigitalActionData(m_ActionTeleport, teleportActionData) && teleportActionData.bActive;
    if (!teleportActionValid)
        CancelTeleportTargeting();
    else if (teleportActionData.bChanged)
    {
        if (teleportActionData.bState)
            BeginTeleportTargeting();
        else
            EndTeleportTargeting(true);
    }

    vr::InputAnalogActionData_t analogActionData;
    bool turnActionRead = GetAnalogActionData(m_ActionTurn, analogActionData);
    if (m_SelfTestEnabled && m_SelfTestTurnStickActive)
    {
        // Self-test: a scripted right stick through the real turn path.
        if (!turnActionRead)
            analogActionData = {};
        analogActionData.bActive = true;
        analogActionData.x = m_SelfTestTurnStickX;
        analogActionData.y = 0.0f;
        turnActionRead = true;
    }

    if (turnActionRead)
    {
        auto applyTurnFromStick = [&](float stickX)
            {
                if (m_SnapTurning)
                {
                    if (!m_PressedTurn && stickX > 0.5f)
                    {
                        m_RotationOffset -= m_SnapTurnAngle;
                        m_PressedTurn = true;
                    }
                    else if (!m_PressedTurn && stickX < -0.5f)
                    {
                        m_RotationOffset += m_SnapTurnAngle;
                        m_PressedTurn = true;
                    }
                    else if (stickX < 0.3f && stickX > -0.3f)
                    {
                        m_PressedTurn = false;
                    }
                }
                // Smooth turning
                else
                {
                    float deadzone = 0.2f;
                    float xNormalized = (abs(stickX) - deadzone) / (1 - deadzone);
                    if (stickX > deadzone)
                    {
                        m_RotationOffset -= m_TurnSpeed * deltaTime * xNormalized;
                    }
                    if (stickX < -deadzone)
                    {
                        m_RotationOffset += m_TurnSpeed * deltaTime * xNormalized;
                    }
                }
            };

        // Right stick forward jumps and back crouches (hold); turning pauses while
        // the stick is pushed mostly forward or back.
        {
            const float sx = analogActionData.x, sy = analogActionData.y;
            const bool vertical = std::fabs(sy) > std::fabs(sx) * 1.2f;
            const bool wasJump = m_StickJumpDown, wasCrouch = m_StickCrouchDown;
            if (!m_StickJumpCrouchEnabled || m_TeleportTargetingActive)
            {
                m_StickJumpDown = m_StickCrouchDown = false;
            }
            else
            {
                m_StickJumpDown = m_StickJumpDown ? sy > 0.45f : (sy > 0.75f && vertical);
                m_StickCrouchDown = m_StickCrouchDown ? sy < -0.45f : (sy < -0.75f && vertical);
            }
            m_StickJumpPressed = m_StickJumpDown && !wasJump;
            m_StickCrouchPressed = m_StickCrouchDown && !wasCrouch;
        }
        if (!m_TeleportTargetingActive && !m_StickJumpDown && !m_StickCrouchDown)
            applyTurnFromStick(analogActionData.x);


        // Wrap from 0 to 360
        m_RotationOffset -= 360 * std::floor(m_RotationOffset / 360);
    }
    else
    {
    }

    // TODO: Instead of ClientCmding, override Usercmd in CreateMove
#if 0
    if (GetAnalogActionData(m_ActionWalk, analogActionData))
    {
        bool pushingStickX = true;
        bool pushingStickY = true;
        if (analogActionData.y > 0.5)
        {
            m_Game->ClientCmd_Unrestricted("-back");
            m_Game->ClientCmd_Unrestricted("+forward");
        }
        else if (analogActionData.y < -0.5)
        {
            m_Game->ClientCmd_Unrestricted("-forward");
            m_Game->ClientCmd_Unrestricted("+back");
        }
        else
        {
            m_Game->ClientCmd_Unrestricted("-back");
            m_Game->ClientCmd_Unrestricted("-forward");
            pushingStickY = false;
        }

        if (analogActionData.x > 0.5)
        {
            m_Game->ClientCmd_Unrestricted("-moveleft");
            m_Game->ClientCmd_Unrestricted("+moveright");
        }
        else if (analogActionData.x < -0.5)
        {
            m_Game->ClientCmd_Unrestricted("-moveright");
            m_Game->ClientCmd_Unrestricted("+moveleft");
        }
        else
        {
            m_Game->ClientCmd_Unrestricted("-moveright");
            m_Game->ClientCmd_Unrestricted("-moveleft");
            pushingStickX = false;
        }

        m_PushingThumbstick = pushingStickX || pushingStickY;
    }
    else
    {
        m_Game->ClientCmd_Unrestricted("-forward");
        m_Game->ClientCmd_Unrestricted("-back");
        m_Game->ClientCmd_Unrestricted("-moveleft");
        m_Game->ClientCmd_Unrestricted("-moveright");
    }
#else
    // Movement via console commands disabled; handled in Hooks::dCreateMove via CUserCmd.
#endif


    l4d2vr_pistol_sync::State leftPistolReloadState{};
    const bool leftPistolPhysicalReload = leftHeldPistol &&
        ((ReadPistolMagazineState(localPlayer, reinterpret_cast<C_WeaponCSBase*>(localPlayer->GetActiveWeapon()), leftPistolReloadState) &&
            l4d2vr_pistol_reload::MatchesSingleHand(leftPistolReloadState, l4d2vr_pistol::Hand::Left)) ||
            (PistolMagazineProtocolSupported() && IsMagazineInteractionManualActive() &&
                m_MagazineInteractionPistolHandle != 0u &&
                m_MagazineInteractionWeapon == reinterpret_cast<C_WeaponCSBase*>(localPlayer->GetActiveWeapon()) &&
                m_MagazineInteractionSession.OwnerTag() == reinterpret_cast<uintptr_t>(localPlayer)));
    // Physical dual reload (vr_dual_reload.h): with a host transaction the stock
    // reload stays gated like any physical gun; without one the stock reload
    // is pulsed when both magazines seat (UpdateDualPistolReload).
    const bool dualPhysicalReload = dualPistolsActive && DualReloadUsesPhysicalPath();
    const bool dualHostReload = dualPhysicalReload && DualReloadHostTransactionAvailable() &&
        GetTickCount64() >= m_DualReloadNativeWindowUntilMs.load(std::memory_order_acquire);
    const bool nativeDualReload = m_DualPistolsNativeReloadFallbackEnabled &&
        ((nativeDualPistols && !dualHostReload) || (leftHeldPistol && !leftPistolPhysicalReload));
    nativeDualReloadState = nativeDualReload ? 1u : 0u;

    const bool jumpGestureActive = m_MotionGesturesEnabled && currentTime < m_JumpGestureHoldUntil;

    // While aiming teleport, Use remains reserved as a modifier that ignores
    // playerclip barriers. Normal Use behavior is otherwise unchanged.
    const bool physicalUseDown = PressedDigitalAction(m_ActionUse);
    const bool wantUse = physicalUseDown && !m_TeleportTargetingActive;
    const bool vrAwareServerSupportPath = !m_ForceNonVRServerMovement;
    m_ServerUseControllerAimActive = vrAwareServerSupportPath && wantUse;
    if (m_ServerUseControllerAimActive)
    {
        m_ServerUseControllerAimUntil =
            std::chrono::steady_clock::now() +
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                std::chrono::duration<float>(0.20f));
    }

    // Scope realtime adjustment uses Use + left stick while scoped-in.
    // Vertical adjusts magnification FOV; horizontal adjusts scope overlay size.
    // The left stick is reserved here, so normal movement is suppressed while either axis is active.
    const bool scopeFovAdjustAllowed = wantUse && IsScopeActive() && m_ScopeWeaponIsFirearm;
    bool scopeAnalogAdjustingNow = false;
    if (scopeFovAdjustAllowed)
    {
        vr::InputAnalogActionData_t scopeWalkData{};
        if (GetAnalogActionData(m_ActionWalk, scopeWalkData))
        {
            constexpr float deadzone = 0.25f;
            const float dtSeconds = std::clamp(deltaTime * 0.001f, 0.0f, 0.1f);

            auto normalizeStick = [deadzone](float value)
            {
                const float absValue = std::fabs(value);
                if (absValue <= deadzone)
                    return 0.0f;
                const float normalized = (absValue - deadzone) / (1.0f - deadzone);
                return value < 0.0f ? -normalized : normalized;
            };

            const float nx = normalizeStick(scopeWalkData.x);
            const float ny = normalizeStick(scopeWalkData.y);
            if ((!IsPhysicalScopeMode() && std::fabs(nx) > 0.0001f) || std::fabs(ny) > 0.0001f)
            {
                m_ScopeFovAdjustSuppressWalk = true;
                scopeAnalogAdjustingNow = true;
            }

            bool scopeChanged = false;
            if (std::fabs(ny) > 0.0001f)
            {
                m_ScopeFov = std::clamp(
                    m_ScopeFov - ny * std::max(0.0f, m_ScopeFovAdjustSpeed) * dtSeconds,
                    std::min(m_ScopeFovMin, m_ScopeFovMax),
                    std::max(m_ScopeFovMin, m_ScopeFovMax));

                // UpdateTracking() runs before ProcessInput() in the update loop.
                // Keep this set for the next tracking update so changing FOV does not also
                // re-scale the current aim angle and pull the zoom center off the reticle.
                m_ScopeFovAdjustingThisFrame = true;
                scopeChanged = true;
            }

            if (!IsPhysicalScopeMode() && std::fabs(nx) > 0.0001f)
            {
                m_ScopeOverlayWidthMeters = std::clamp(
                    m_ScopeOverlayWidthMeters + nx * std::max(0.0f, m_ScopeSizeAdjustSpeed) * dtSeconds,
                    std::min(m_ScopeSizeMin, m_ScopeSizeMax),
                    std::max(m_ScopeSizeMin, m_ScopeSizeMax));
                scopeChanged = true;
            }

            if (scopeChanged)
            {
                ScopeAdjustment& adjustment = EnsureScopeAdjustment(m_CurrentScopeAdjustmentKey);
                adjustment.fov = std::clamp(m_ScopeFov, m_ScopeFovMin, m_ScopeFovMax);
                adjustment.widthMeters = std::clamp(m_ScopeOverlayWidthMeters, m_ScopeSizeMin, m_ScopeSizeMax);
                adjustment.overlayOffset = { m_ScopeOverlayXOffset, m_ScopeOverlayYOffset, m_ScopeOverlayZOffset };
                m_ScopeAdjustmentsDirty = true;
            }
        }
    }

    if (scopeAnalogAdjustingNow)
    {
        m_ScopeAnalogAdjustActive = true;
    }
    else if (m_ScopeAnalogAdjustActive)
    {
        m_ScopeAnalogAdjustActive = false;
        if (m_ScopeAdjustmentsDirty)
            SaveScopeAdjustments();
    }

    if (wantUse && !m_UseCmdOwned)
    {
        m_Game->ClientCmd_Unrestricted("+use");
        m_UseCmdOwned = true;
    }
    else if (!wantUse && m_UseCmdOwned)
    {
        m_Game->ClientCmd_Unrestricted("-use");
        m_UseCmdOwned = false;
    }

    auto getActionState = [&](vr::VRActionHandle_t* handle, vr::InputDigitalActionData_t& data, bool& isDown, bool& justPressed)
        {
            isDown = false;
            justPressed = false;
            if (!handle)
                return false;

            const bool valid = GetDigitalActionData(*handle, data);
            if (!valid)
                return false;

            isDown = data.bState;
            justPressed = data.bState && data.bChanged;
            return true;
        };

    auto getComboStates = [&](const ActionCombo& combo,
        vr::InputDigitalActionData_t& primaryData,
        vr::InputDigitalActionData_t& secondaryData,
        bool& primaryDown,
        bool& secondaryDown,
        bool& primaryJustPressed,
        bool& secondaryJustPressed)
        {
            if (!combo.primary)
                return false;

            const bool primaryValid = getActionState(combo.primary, primaryData, primaryDown, primaryJustPressed);
            if (!combo.secondary)
            {
                secondaryDown = true;
                secondaryJustPressed = false;
                secondaryData = {};
                return primaryValid;
            }

            const bool secondaryValid = getActionState(combo.secondary, secondaryData, secondaryDown, secondaryJustPressed);
            return primaryValid && secondaryValid;
        };

    bool suppressReload = false;
    bool suppressCrouch = false;
    bool suppressSecondaryAttack = false;

    auto originMatchesRole = [&](vr::VRInputValueHandle_t origin, vr::ETrackedControllerRole role) -> bool
        {
            if (!m_Input || !m_System ||
                (role != vr::TrackedControllerRole_LeftHand && role != vr::TrackedControllerRole_RightHand))
                return false;
            const auto frame = m_InputActionFrame.Read();
            const bool physicalLeft = role == vr::TrackedControllerRole_LeftHand;
            vr::VRInputValueHandle_t source = vr::k_ulInvalidInputValueHandle;
            if (!l4d2vr_input::ActionFrame::Ready(frame) ||
                m_Input->GetInputSourceHandle(physicalLeft ? "/user/hand/left" : "/user/hand/right", &source) != vr::VRInputError_None)
                return false;
            return l4d2vr_hand_input::ValidateOrigin(m_Input, m_System, origin, source,
                GetPhysicalControllerIndexForHand(physicalLeft)) && m_InputActionFrame.Matches(frame);
        };
    auto roleForGameplayHand = [&](bool leftHand) -> vr::ETrackedControllerRole
        {
            return IsGameplayHandLeftPhysical(leftHand)
                ? vr::TrackedControllerRole_LeftHand
                : vr::TrackedControllerRole_RightHand;
        };
    const vr::ETrackedControllerRole gameplayLeftRole = roleForGameplayHand(true);
    const vr::ETrackedControllerRole gameplayRightRole = roleForGameplayHand(false);

    bool rightGripValid = false, rightGripDown = false, rightGripJustPressed = false;
    const auto gripFrame = m_InputActionFrame.Read();
    if ((m_GripReleaseDropEnabled || m_BodyGripInventoryEnabled || leftPistolPhysicalReload) && m_Input &&
        (l4d2vr_input::ActionFrame::Ready(gripFrame) || l4d2vr_selftest::Get().active.load(std::memory_order_acquire)) &&
        m_ActionWeaponGrip != vr::k_ulInvalidActionHandle)
    {
        const bool physicalLeft = IsGameplayHandLeftPhysical(false);
        const char* gripSourcePath = physicalLeft
            ? "/user/hand/left" : "/user/hand/right";
        vr::InputDigitalActionData_t gripData{};
        // The item hand's own grip binding (the off-hand grip action while the
        // configured off hand holds the item, vr_item_hand.h).
        if (l4d2vr_hand_input::ReadDigitalForHand(m_Input, m_System, m_InputActionFrame,
            ItemHandRoleAction(m_ActionWeaponGrip), gripSourcePath, GetPhysicalControllerIndexForHand(physicalLeft), gripData))
        {
            rightGripValid = gripData.bActive;
            rightGripDown = gripData.bActive && gripData.bState;
            rightGripJustPressed = rightGripDown && gripData.bChanged &&
                !l4d2vr_input::ActionFrame::SuppressEdges(gripFrame);
            weaponGripInputState = gripData.bActive
                ? (1u | (gripData.bState ? 2u : 0u)) : 0u;
        }
        else
        {
            // Diagnostics only: the per-hand read also checks which device produced
            // the press, and a press from an unverified device must never count
            // (it could be the other hand). Log why it was rejected.
            vr::InputDigitalActionData_t plain{};
            if (GetDigitalActionData(m_ActionWeaponGrip, plain) && plain.bActive)
            {
                static uint64_t s_LastGripFallbackLogMs = 0;
                const uint64_t nowMs = GetTickCount64();
                if (plain.bState && nowMs - s_LastGripFallbackLogMs >= 10000u)
                {
                    s_LastGripFallbackLogMs = nowMs;
                    vr::InputOriginInfo_t origin{};
                    origin.trackedDeviceIndex = vr::k_unTrackedDeviceIndexInvalid;
                    if (m_Input)
                        m_Input->GetOriginTrackedDeviceInfo(plain.activeOrigin, &origin, sizeof(origin));
                    Game::logMsg("[VR][Grip] weapon grip pressed but the per-hand check rejected it (origin device %u, expected %u)",
                        origin.trackedDeviceIndex, GetPhysicalControllerIndexForHand(physicalLeft));
                }
            }
        }
    }

    vr::InputDigitalActionData_t primaryAttackActionData{};
    bool primaryAttackDown = false;
    {
        // One line whenever either grip action changes: proves what the runtime sends.
        static uint32_t s_LastGripActionBits = ~0u;
        vr::InputDigitalActionData_t weaponGripPlain{}, offHandGripPlain{};
        const bool weaponGripRead = m_ActionWeaponGrip != vr::k_ulInvalidActionHandle &&
            GetDigitalActionData(m_ActionWeaponGrip, weaponGripPlain);
        const bool offHandGripRead = m_ActionOffHandGrip != vr::k_ulInvalidActionHandle &&
            GetDigitalActionData(m_ActionOffHandGrip, offHandGripPlain);
        const uint32_t bits = (weaponGripRead ? 1u : 0u) | (weaponGripPlain.bActive ? 2u : 0u) |
            (weaponGripPlain.bState ? 4u : 0u) | (offHandGripRead ? 8u : 0u) |
            (offHandGripPlain.bActive ? 16u : 0u) | (offHandGripPlain.bState ? 32u : 0u) |
            (rightGripValid ? 64u : 0u) | (rightGripDown ? 128u : 0u);
        if (bits != s_LastGripActionBits)
        {
            s_LastGripActionBits = bits;
            Game::logMsg("[VR][GripInput] weapon grip read=%d active=%d down=%d (per-hand valid=%d down=%d) | off-hand grip read=%d active=%d down=%d",
                weaponGripRead ? 1 : 0, weaponGripPlain.bActive ? 1 : 0, weaponGripPlain.bState ? 1 : 0,
                rightGripValid ? 1 : 0, rightGripDown ? 1 : 0,
                offHandGripRead ? 1 : 0, offHandGripPlain.bActive ? 1 : 0, offHandGripPlain.bState ? 1 : 0);
        }
    }
    // Toggle grips: one firm squeeze takes an item and keeps it, the next lets
    // it go. Everything below sees the virtual "held" grip. The right grip stays
    // a plain hold while it works the magazine of a left-held pistol.
    {
        const bool toggleApplies = m_GripToggleEnabled && !leftHeldPistol &&
            (m_GripReleaseDropEnabled || m_BodyGripInventoryEnabled);
        l4d2vr_grip_toggle::Input toggleInput{};
        toggleInput.enabled = toggleApplies;
        toggleInput.active = rightGripValid;
        toggleInput.rawDown = rightGripDown;
        toggleInput.ready = localPlayer && !isObserverOrIdle && !m_SuppressPlayerInput &&
            m_FirstPersonControlReady.load(std::memory_order_acquire) &&
            !m_RenderPlayerIncap.load(std::memory_order_relaxed) &&
            !m_RenderPlayerControlledBySI.load(std::memory_order_relaxed);
        toggleInput.nowMs = GetTickCount64();
        toggleInput.takeSerial = m_GripDrawSerial.load(std::memory_order_acquire) +
            m_GripToggleAdoptSerial.load(std::memory_order_acquire);
        toggleInput.pickupSerial = m_GripTogglePickupSerial.load(std::memory_order_acquire);
        toggleInput.heldItemTag = localPlayer
            ? static_cast<uint32_t>(reinterpret_cast<uintptr_t>(localPlayer->GetActiveWeapon())) : 0u;
        toggleInput.inOwnHolster = m_HolsterHandInOwnZone.load(std::memory_order_acquire);
        toggleInput.inOtherHolster = m_HolsterHandOverOtherZone.load(std::memory_order_acquire);
        {
            // The physical squeeze (not the toggled grip) pauses gun bashes: a
            // reach, squeeze and draw is not a bash.
            static bool s_PrevRawGrip = false;
            const bool raw = rightGripValid && rightGripDown;
            m_WeaponGripPhysicalDown = raw;
            if (raw != s_PrevRawGrip)
            {
                const uint64_t until = GetTickCount64() + (raw ? 700u : 300u);
                if (until > m_GunBashGripBlockUntilMs.load(std::memory_order_acquire))
                    m_GunBashGripBlockUntilMs.store(until, std::memory_order_release);
            }
            s_PrevRawGrip = raw;
        }
        if (m_ItemHandFreshPress)
        {
            // A free-hand holster draw: the new item hand's squeeze is a press.
            m_ItemHandFreshPress = false;
            m_GripToggle.ExpectFreshPress();
        }
        if (m_ItemHandAdoptGrip)
        {
            // The item just changed hands: this grip already holds it.
            m_ItemHandAdoptGrip = false;
            m_GripToggle.Adopt(rightGripValid && rightGripDown, toggleApplies && m_ItemHandAdoptHeld);
        }
        if (m_GripToggleRehold.exchange(false, std::memory_order_acq_rel) && toggleApplies)
        {
            // 2.0.12: the squeeze let go away from any holster and nothing is
            // dropped: the hand keeps the item, held as before.
            m_GripToggle.Adopt(rightGripValid && rightGripDown, true);
        }
        const bool wasHeld = m_GripToggle.Held();
        const bool virtualDown = m_GripToggle.Update(toggleInput);
        m_GripToggleHeldTag.store(toggleApplies ? m_GripToggle.PinnedTag() : 0u, std::memory_order_release);
        if (toggleApplies && rightGripValid)
        {
            rightGripJustPressed = virtualDown && !wasHeld;
            rightGripDown = virtualDown;
            weaponGripInputState = 1u | (virtualDown ? 2u : 0u);
            if (virtualDown != wasHeld && m_VrHandsDebugLog)
                Game::logMsg("[VR][GripToggle] %s", virtualDown ? "held" : "released");
        }
        UpdateItemHandGripTransitions(localPlayer, isObserverOrIdle, leftHeldPistol || dualPistolsActive,
            toggleApplies, rightGripValid, rightGripDown, rightGripJustPressed, weaponGripInputState);
    }
    bool primaryAttackJustPressed = false;
    getActionState(&m_ActionPrimaryAttack, primaryAttackActionData, primaryAttackDown, primaryAttackJustPressed);
    m_PrimaryAttackDown = false;

    vr::InputDigitalActionData_t jumpActionData{};
    bool jumpButtonDown = false;
    bool jumpJustPressed = false;
    bool jumpDataValid = getActionState(&m_ActionJump, jumpActionData, jumpButtonDown, jumpJustPressed);

    vr::InputDigitalActionData_t useActionData{};
    bool useButtonDown = false;
    bool useJustPressed = false;
    getActionState(&m_ActionUse, useActionData, useButtonDown, useJustPressed);

    vr::InputDigitalActionData_t crouchActionData{};
    bool crouchButtonDown = false;
    bool crouchJustPressed = false;
    bool crouchDataValid = getActionState(&m_ActionCrouch, crouchActionData, crouchButtonDown, crouchJustPressed);
    if (m_StickJumpDown || m_StickJumpPressed)
    {
        jumpDataValid = true;
        jumpButtonDown = true;
        jumpJustPressed = jumpJustPressed || m_StickJumpPressed;
    }
    if (m_StickCrouchToggle)
    {
        // Stick back toggles crouch; jumping stands up.
        if (m_StickCrouchPressed)
            m_CrouchToggleActive = !m_CrouchToggleActive;
        if (m_StickJumpPressed)
            m_CrouchToggleActive = false;
    }
    else if (m_StickCrouchDown || m_StickCrouchPressed)
    {
        crouchDataValid = true;
        crouchButtonDown = true;
        crouchJustPressed = crouchJustPressed || m_StickCrouchPressed;
    }

    vr::InputDigitalActionData_t resetActionData{};
    [[maybe_unused]] bool resetButtonDown = false;
    bool resetJustPressed = false;
    bool resetDataValid = getActionState(&m_ActionResetPosition, resetActionData, resetButtonDown, resetJustPressed);

    vr::InputDigitalActionData_t reloadActionData{};
    bool reloadButtonDown = false;
    bool reloadJustPressed = false;
    bool reloadDataValid = getActionState(&m_ActionReload, reloadActionData, reloadButtonDown, reloadJustPressed);

    vr::InputDigitalActionData_t offHandGripData{};
    bool offHandGripDown = false;
    bool offHandGripJustPressed = false;
    // The self-test's scripted grip has no device origin (vr_selftest.h).
    const bool offHandGripValid = getActionState(&m_ActionOffHandGrip,
        offHandGripData, offHandGripDown, offHandGripJustPressed) && offHandGripData.bActive &&
        (originMatchesRole(offHandGripData.activeOrigin, gameplayLeftRole) ||
            l4d2vr_selftest::Get().active.load(std::memory_order_acquire));
    if (!offHandGripValid)
        offHandGripDown = offHandGripJustPressed = false;
    if (m_BodyGripInventoryEnabled && m_HolsterPavlovLayoutEnabled)
    {
        // The off hand can swap holsters too: a squeeze inside a holster switches
        // to that item (or puts the held item away inside its own holster). The
        // press then belongs to the holster until released, so it never also
        // grabs a magazine or the foregrip.
        static bool s_LeftHolsterLatched = false;
        if (s_LeftHolsterLatched)
        {
            if (!offHandGripDown)
                s_LeftHolsterLatched = false;
            offHandGripDown = offHandGripJustPressed = false;
        }
        else if (offHandGripJustPressed && localPlayer && !isObserverOrIdle && !m_SuppressPlayerInput &&
            m_FirstPersonControlReady.load(std::memory_order_acquire) && !MagazineInteractionOwnsGrip(true))
        {
            l4d2vr_holster::BodyFrame frame{};
            if (GetHolsterBodyFrame(frame))
            {
                std::uint32_t occupied = 0u;
                for (int slot = 0; slot < l4d2vr_holster::kZoneCount; ++slot)
                    if (localPlayer->Weapon_GetSlot(slot))
                        occupied |= 1u << slot;
                int activeSlot = -1;
                C_BaseCombatWeapon* const active = localPlayer->GetActiveWeapon();
                for (int slot = 0; slot < l4d2vr_holster::kZoneCount; ++slot)
                    if (active && localPlayer->Weapon_GetSlot(slot) == active)
                        activeSlot = slot;
                // Empty hands: the active item is the other hand's (it puts it
                // away itself) or stowed (UpdateChestSling lets this hand take
                // it back), so its holster is not this hand's to draw from.
                // A stowed item nearer to this hand than any other holster is
                // taken back there (nearest grab wins), not passed over.
                // 2.0.9: any part of an item hanging on the body takes the
                // squeeze (not while this hand is on the held gun's foregrip,
                // bolt or magazine: HolsterBodyItemsFor).
                RefreshHolsterBodyItems(localPlayer);
                const l4d2vr_holster::BodyItems* const leftItems = HolsterBodyItemsFor(true);
                const bool stowedNearest = m_HolsterEmptyHands && activeSlot >= 0 && ChestSlingActive() &&
                    StowedSlot() == activeSlot &&
                    HandAtStowedItem(frame, m_LeftControllerPosAbs, occupied & ~(1u << activeSlot), leftItems);
                if (m_HolsterEmptyHands && activeSlot >= 0)
                    occupied &= ~(1u << activeSlot);
                l4d2vr_holster::Zone zone = stowedNearest ? l4d2vr_holster::Zone::None :
                    l4d2vr_holster::FindZone(frame, m_HolsterLayout, m_LeftControllerPosAbs, occupied, nullptr, leftItems,
                        nullptr, m_HolsterHoverZone[0]);
                LogHolsterGripPress(true, &frame, m_LeftControllerPosAbs, true, static_cast<int>(zone), activeSlot);
                if (zone == l4d2vr_holster::Zone::None)
                    Game::logMsg("[VR][Holster] free hand press: no take (%s)",
                        stowedNearest ? "the stowed item is nearer (taken back by the sling logic)" : "no holster in reach");
                // 2.0.12 (review s12 7a, G1): only an empty hand takes from the
                // body. This hand is not empty while it holds the left pistol,
                // the foregrip or a magazine/shell. Without ambidextrous items
                // the drawn item goes to the item hand, which must be empty too.
                if (zone != l4d2vr_holster::Zone::None && m_HolsterGrabRequiresEmptyHand)
                {
                    const bool leftEmpty = !leftHeldPistol && !dualPistolsActive && !m_VrHandsTwoHandedGripActive &&
                        !m_MagazineInteractionLeftHandHolding && !IsMagazineInteractionLeftHandActive();
                    const bool itemHandEmpty = activeSlot < 0 || (ChestSlingActive() && StowedSlot() == activeSlot);
                    const char* refused = !leftEmpty ? "the hand holds something" :
                        (!m_AmbidextrousItemHands && !itemHandEmpty) ? "the item hand holds something" : nullptr;
                    if (refused)
                    {
                        Game::logMsg("[VR][Holster] free hand at slot%d: no take (%s)",
                            l4d2vr_holster::SlotIndex(zone) + 1, refused);
                        zone = l4d2vr_holster::Zone::None;
                    }
                }
                if (zone != l4d2vr_holster::Zone::None && m_AmbidextrousItemHands &&
                    l4d2vr_holster::SlotIndex(zone) != activeSlot && !leftHeldPistol && !dualPistolsActive &&
                    ItemHandReady(localPlayer, isObserverOrIdle))
                {
                    // Ambidextrous: the hand that draws holds the item. 2.0.15
                    // (s15 bug 1): the draw is sent now (the holster block below)
                    // and the hands change only once the game has switched to
                    // the drawn item (m_FreeHandDraw): the item in the other hand
                    // never moves to this one, and a refused draw moves nothing.
                    // (2.0.11-2.0.14 moved the hands first; since 2.0.12 the
                    // weapon-hand logic then saw a hand holding the active item
                    // and never drew.)
                    const bool drawLeft = IsGameplayHandLeftPhysical(true);
                    m_FreeHandDraw.Start(l4d2vr_holster::SlotIndex(zone), drawLeft,
                        reinterpret_cast<uintptr_t>(active), GetTickCount64());
                    m_LeftHolsterRequestSlot = l4d2vr_holster::SlotIndex(zone);
                    s_LeftHolsterLatched = true;
                    offHandGripDown = offHandGripJustPressed = false;
                    Game::logMsg("[VR][Holster] free hand draws slot=%d into the %s hand (the held item stays until the switch lands)",
                        l4d2vr_holster::SlotIndex(zone) + 1, drawLeft ? "left" : "right");
                }
                else if (zone != l4d2vr_holster::Zone::None)
                {
                    m_LeftHolsterRequestSlot = l4d2vr_holster::SlotIndex(zone);
                    s_LeftHolsterLatched = true;
                    offHandGripDown = offHandGripJustPressed = false;
                }
            }
        }
    }
    pistolOffhandGripState = offHandGripValid && offHandGripData.bActive
        ? (1u | (offHandGripDown ? 2u : 0u)) : 0u;
    const bool leftPistolPickup = m_DualPistolsIndependentHandsEnabled && HandContactPickupActive() &&
        nativePistol && !nativeDualPistols && !leftHeldPistol && offHandGripDown &&
        !m_SuppressPlayerInput && !m_MouseModeEnabled && !useButtonDown;
    m_PistolUseLeft.store(leftPistolPickup, std::memory_order_release);
    vr::InputDigitalActionData_t magazineReleaseData{};
    bool magazineReleaseDown = false;
    bool magazineReleaseJustPressed = false;
    getActionState(&m_ActionMagazineRelease, magazineReleaseData,
        magazineReleaseDown, magazineReleaseJustPressed);
    m_MagazineReleaseJustPressed = magazineReleaseJustPressed;
    const bool nativeDualReloadPulse = m_DualPistolNativeReloadPulse.Update(
        nativeDualReload && !m_SuppressPlayerInput,
        dualPhysicalReload && nativeDualPistols
            ? m_DualReloadNativePulse.exchange(false, std::memory_order_acq_rel) : magazineReleaseJustPressed,
        static_cast<uint32_t>(GetTickCount64()));
    if (nativeDualReloadPulse) nativeDualReloadState |= 2u;

    vr::InputDigitalActionData_t secondaryAttackActionData{};
    bool secondaryAttackActive = false;
    bool secondaryAttackJustPressed = false;
    bool secondaryAttackDataValid = getActionState(
        &m_ActionSecondaryAttack,
        secondaryAttackActionData,
        secondaryAttackActive,
        secondaryAttackJustPressed);
    if (m_MenuPointerSuppressTriggers)
    {
        // A trigger that clicked a menu with the laser pointer stays out of
        // gameplay until both triggers are released (no shot on "Resume").
        if (!primaryAttackDown && !secondaryAttackActive)
            m_MenuPointerSuppressTriggers = false;
        primaryAttackDown = primaryAttackJustPressed = false;
        secondaryAttackActive = secondaryAttackJustPressed = false;
    }
    // The free (off) hand's trigger, read before it can become a shove or a
    // left pistol shot. With MagazineInteractionTriggerInteractions it does the
    // small reload interactions instead (Pavlov: grips grab, triggers interact).
    const bool offHandTriggerValid = secondaryAttackDataValid && secondaryAttackActionData.bActive &&
        (originMatchesRole(secondaryAttackActionData.activeOrigin, gameplayLeftRole) ||
            l4d2vr_selftest::Get().active.load(std::memory_order_acquire));
    const bool offHandTriggerDown = offHandTriggerValid && secondaryAttackActive;
    const bool offHandTriggerJustPressed = offHandTriggerValid && secondaryAttackJustPressed;

    const bool dualTriggerRouting = (dualPistolsActive || leftHeldPistol) && m_EncodeVRUsercmd &&
        !m_ForceNonVRServerMovement && Hooks::s_ServerUnderstandsVR;
    bool dualLeftTriggerDown = false;
    if (dualTriggerRouting && m_System)
    {
        const auto validHand = [&](bool gameplayLeft)
        {
            const auto index = GetPhysicalControllerIndexForHand(IsGameplayHandLeftPhysical(gameplayLeft));
            return index < vr::k_unMaxTrackedDeviceCount && m_Poses[index].bPoseIsValid && m_Poses[index].bDeviceIsConnected;
        };
        const bool rightActive = primaryAttackActionData.bActive && validHand(false);
        const bool leftActive = secondaryAttackActionData.bActive && validHand(true);
        dualTriggerState = (rightActive ? 1u : 0u) | (rightActive && primaryAttackDown ? 2u : 0u) |
            (leftActive ? 4u : 0u) | (leftActive && secondaryAttackActive ? 8u : 0u);
        dualLeftTriggerDown = (dualTriggerState & 8u) != 0u;
        secondaryAttackActive = false; // Left trigger fires its pistol rather than shoving.
        secondaryAttackJustPressed = false;
    }
    // A left-held pistol or akimbo pair keeps its own trigger and the old
    // grip-based reload; everything else reloads with the free hand's trigger.
    const bool triggerInteractions = m_MagazineInteractionTriggerInteractions && !leftHeldPistol &&
        !dualTriggerRouting && !m_MouseModeEnabled;

    // Motion-only shoves and melee: the triggers never shove (secondary) with
    // guns, melee weapons or throwables, and never swing a melee weapon (the
    // chainsaw still runs on the trigger). Physical motion does both
    // (vr/vr_melee_motion.inl). Medkits, pills and adrenaline keep secondary
    // for healing and giving.
    int triggerWeaponId = 0;
    if (localPlayer && localPlayer->GetActiveWeapon())
        triggerWeaponId = static_cast<int>(reinterpret_cast<C_WeaponCSBase*>(localPlayer->GetActiveWeapon())->GetWeaponID());
    const bool motionOnlyMeleeTriggerBlock = m_MotionOnlyMeleeAndShove && m_IsVREnabled && !m_MouseModeEnabled &&
        triggerWeaponId == C_WeaponCSBase::WeaponID::MELEE && m_MeleeMotionSwingEligible;
    if (m_MotionOnlyMeleeAndShove && m_IsVREnabled && !m_MouseModeEnabled &&
        (l4d2vr_calibration::IsFirearm(triggerWeaponId) || triggerWeaponId == C_WeaponCSBase::WeaponID::MELEE ||
            triggerWeaponId == C_WeaponCSBase::WeaponID::CHAINSAW || triggerWeaponId == C_WeaponCSBase::WeaponID::MOLOTOV ||
            triggerWeaponId == C_WeaponCSBase::WeaponID::PIPE_BOMB || triggerWeaponId == C_WeaponCSBase::WeaponID::VOMITJAR))
    {
        secondaryAttackActive = false;
        secondaryAttackJustPressed = false;
    }
    if (motionOnlyMeleeTriggerBlock)
    {
        primaryAttackDown = false;
        primaryAttackJustPressed = false;
    }
    // The free hand's trigger never shoves or fires while a gun is in the other
    // hand: it belongs to magazines, slides and bolts (motion shoves still work).
    const bool freeHandTriggerOwnedByGun = triggerInteractions && offHandTriggerValid &&
        l4d2vr_calibration::IsFirearm(triggerWeaponId);
    if (freeHandTriggerOwnedByGun)
    {
        secondaryAttackActive = false;
        secondaryAttackJustPressed = false;
    }
    m_FreeHandTriggerDown.store(offHandTriggerDown, std::memory_order_release);

    // Manual magazine handling uses the gameplay left/off hand. In LeftHanded mode
    // that is the physical right controller after the pose remap in GetPoses().
    const bool reloadFromLeftHand =
        reloadDataValid && reloadActionData.bActive &&
        originMatchesRole(reloadActionData.activeOrigin, gameplayLeftRole);
    const bool crouchFromLeftHand =
        crouchDataValid && crouchActionData.bActive &&
        originMatchesRole(crouchActionData.activeOrigin, gameplayLeftRole);
    const bool jumpFromLeftHand =
        jumpDataValid && jumpActionData.bActive &&
        originMatchesRole(jumpActionData.activeOrigin, gameplayLeftRole);
    const bool secondaryAttackFromLeftHand =
        secondaryAttackDataValid && secondaryAttackActionData.bActive &&
        originMatchesRole(secondaryAttackActionData.activeOrigin, gameplayLeftRole);

    vr::InputDigitalActionData_t inventoryQuickSwitchActionData{};
    bool inventoryQuickSwitchDown = false;
    bool inventoryQuickSwitchJustPressed = false;
    bool inventoryQuickSwitchDataValid = getActionState(
        &m_ActionInventoryQuickSwitch,
        inventoryQuickSwitchActionData,
        inventoryQuickSwitchDown,
        inventoryQuickSwitchJustPressed);

    auto actionComesFromGameplayRightHand = [&](
        bool dataValid,
        const vr::InputDigitalActionData_t& data) -> bool
        {
            if (!dataValid || !data.bActive)
                return false;
            return originMatchesRole(data.activeOrigin, gameplayRightRole);
        };

    const bool reloadCatchInputDown =
        reloadButtonDown &&
        actionComesFromGameplayRightHand(reloadDataValid, reloadActionData);
    const bool jumpCatchInputDown =
        jumpButtonDown &&
        actionComesFromGameplayRightHand(jumpDataValid, jumpActionData);
    const bool crouchCatchInputDown =
        crouchButtonDown &&
        actionComesFromGameplayRightHand(crouchDataValid, crouchActionData);
    const bool inventoryQuickSwitchCatchInputDown =
        inventoryQuickSwitchDown &&
        actionComesFromGameplayRightHand(
            inventoryQuickSwitchDataValid,
            inventoryQuickSwitchActionData);
    const bool objectPullCatchActionDown =
        reloadCatchInputDown ||
        jumpCatchInputDown ||
        crouchCatchInputDown ||
        inventoryQuickSwitchCatchInputDown;

    const bool objectPullCatchInputConsumed = UpdateObjectPullInput(
        localPlayer,
        objectPullCatchActionDown);

    static constexpr uint8_t kObjectPullCatchReloadBit = 1u << 0;
    static constexpr uint8_t kObjectPullCatchJumpBit = 1u << 1;
    static constexpr uint8_t kObjectPullCatchCrouchBit = 1u << 2;
    static constexpr uint8_t kObjectPullCatchInventoryQuickSwitchBit = 1u << 3;
    if (objectPullCatchInputConsumed)
    {
        if (reloadCatchInputDown)
            m_ObjectPullCatchActionSuppressMask |= kObjectPullCatchReloadBit;
        if (jumpCatchInputDown)
            m_ObjectPullCatchActionSuppressMask |= kObjectPullCatchJumpBit;
        if (crouchCatchInputDown)
            m_ObjectPullCatchActionSuppressMask |= kObjectPullCatchCrouchBit;
        if (inventoryQuickSwitchCatchInputDown)
            m_ObjectPullCatchActionSuppressMask |=
                kObjectPullCatchInventoryQuickSwitchBit;
    }

    auto suppressObjectPullCatchActionUntilRelease = [&](
        uint8_t maskBit,
        bool& actionDown,
        bool& actionJustPressed) -> bool
        {
            if ((m_ObjectPullCatchActionSuppressMask & maskBit) == 0)
                return false;

            if (actionDown)
            {
                actionDown = false;
                actionJustPressed = false;
                return true;
            }

            m_ObjectPullCatchActionSuppressMask &=
                static_cast<uint8_t>(~maskBit);
            return false;
        };

    suppressReload |= suppressObjectPullCatchActionUntilRelease(
        kObjectPullCatchReloadBit,
        reloadButtonDown,
        reloadJustPressed);
    suppressObjectPullCatchActionUntilRelease(
        kObjectPullCatchJumpBit,
        jumpButtonDown,
        jumpJustPressed);
    suppressCrouch |= suppressObjectPullCatchActionUntilRelease(
        kObjectPullCatchCrouchBit,
        crouchButtonDown,
        crouchJustPressed);
    suppressObjectPullCatchActionUntilRelease(
        kObjectPullCatchInventoryQuickSwitchBit,
        inventoryQuickSwitchDown,
        inventoryQuickSwitchJustPressed);

    const bool inventoryQuickSwitchHeld =
        m_InventoryQuickSwitchEnabled &&
        inventoryQuickSwitchDataValid &&
        inventoryQuickSwitchDown;
    if (inventoryQuickSwitchHeld)
        m_ReloadGestureHoldUntil = currentTime;
    const bool gestureReloadActive =
        m_MotionGesturesEnabled &&
        !inventoryQuickSwitchHeld &&
        currentTime < m_ReloadGestureHoldUntil;

    const bool vrHandsGripInputEnabled =
        localPlayer &&
        !isObserverOrIdle &&
        (m_VrHandsEnabled || m_NativeViewmodelHandsOnly);
    const bool magazineInteractionInputEnabled =
        m_MagazineInteractionEnabled &&
        vrHandsGripInputEnabled;
    const bool magazineButtonGripInput =
        vrHandsGripInputEnabled &&
        (!magazineInteractionInputEnabled || m_MagazineInteractionUseButtonGripInput);
    const bool magazineFingerCurlInput =
        magazineInteractionInputEnabled &&
        (!m_MagazineInteractionUseButtonGripInput || (m_MagazineInteractionUseButtonGripInput && m_MagazineInteractionSeparateButtonInput));
    std::array<float, 5> magazineInteractionFingerCurls{};
    // The self-test's simulated controllers have no skeleton; its scripted
    // grip buttons stand in for the hand (curls read as open).
    const bool magazineInteractionFingerCurlsValid =
        magazineFingerCurlInput &&
        (ReadMagazineInteractionFingerCurls(magazineInteractionFingerCurls) ||
            l4d2vr_selftest::Get().active.load(std::memory_order_acquire));
    if (!magazineFingerCurlInput)
    {
        m_MagazineInteractionThumbIndexCurlDownPrev = false;
        m_MagazineInteractionThreeFingerCurlDownPrev = false;
    }

    // Trigger interactions: the free hand's trigger takes the grip's place for
    // magazines, shells and slides; the grip keeps the foregrip (below).
    const bool interactionButtonValid = triggerInteractions ? offHandTriggerValid : offHandGripValid;
    const bool interactionButtonDown = triggerInteractions ? offHandTriggerDown : offHandGripDown;
    const bool interactionButtonJustPressed = triggerInteractions ? offHandTriggerJustPressed : offHandGripJustPressed;
    const bool legacySecondarySource = !triggerInteractions && secondaryAttackFromLeftHand;
    const bool legacyMagazineButtonGripDown =
        (interactionButtonValid && interactionButtonDown) ||
        (reloadFromLeftHand && reloadButtonDown) ||
        (crouchFromLeftHand && crouchButtonDown) ||
        (jumpFromLeftHand && jumpButtonDown) ||
        (legacySecondarySource && secondaryAttackActive);
    const bool legacyMagazineButtonGripJustPressed =
        (interactionButtonValid && interactionButtonJustPressed) ||
        (reloadFromLeftHand && reloadJustPressed) ||
        (crouchFromLeftHand && crouchJustPressed) ||
        (jumpFromLeftHand && jumpJustPressed) ||
        (legacySecondarySource && secondaryAttackJustPressed);
    // A retained-left pistol reload uses only the free right grip. Other right
    // buttons keep their gameplay functions, including jump and flashlight.
    const bool magazineButtonGripDown = leftHeldPistol
        ? (rightGripValid && rightGripDown) : legacyMagazineButtonGripDown;
    const bool magazineButtonGripJustPressed = leftHeldPistol
        ? (rightGripValid && rightGripJustPressed) : legacyMagazineButtonGripJustPressed;
    const uint32_t knownMagazineButtons = leftHeldPistol ? (rightGripValid ? 32u : 0u) :
        (interactionButtonValid ? 1u : 0u) | (reloadFromLeftHand ? 2u : 0u) |
        (crouchFromLeftHand ? 4u : 0u) | (jumpFromLeftHand ? 8u : 0u) | (legacySecondarySource ? 16u : 0u);
    const uint32_t downMagazineButtons = leftHeldPistol ? (rightGripDown ? 32u : 0u) :
        (interactionButtonDown ? 1u : 0u) | (reloadButtonDown ? 2u : 0u) |
        (crouchButtonDown ? 4u : 0u) | (jumpButtonDown ? 8u : 0u) | (secondaryAttackActive ? 16u : 0u);
    const uint32_t buttonContext = (leftHeldPistol ? 32u : 31u) |
        (IsGameplayHandLeftPhysical(MagazineReloadSupportIsLeft()) ? 256u : 0u) |
        (triggerInteractions ? 512u : 0u);
    const bool magazineButtonGripAvailable = m_MagazineButtonGripSources.Update(
        knownMagazineButtons, downMagazineButtons, buttonContext);
    const bool magazineGripInputAvailable = magazineButtonGripInput
        ? (magazineButtonGripAvailable && (!m_MagazineInteractionSeparateButtonInput || !magazineFingerCurlInput || magazineInteractionFingerCurlsValid))
        : magazineInteractionFingerCurlsValid;
    const auto previousMagazineGrip = m_MagazineGripInputState.load(std::memory_order_acquire);
    const bool magazineGripRecovered = (previousMagazineGrip & 1u) == 0u &&
        l4d2vr_input::GripSample::Generation(previousMagazineGrip) != 0u;
    const bool magazineButtonGripJustPressedFromReload = reloadFromLeftHand && reloadJustPressed;
    const bool magazineButtonGripJustPressedFromOther =
        (crouchFromLeftHand && crouchJustPressed) ||
        (jumpFromLeftHand && jumpJustPressed) ||
        (legacySecondarySource && secondaryAttackJustPressed);
    const bool allowGameplayInputOnTwoHandedGripRelease =
        !leftHeldPistol && magazineButtonGripInput &&
        magazineButtonGripJustPressedFromReload &&
        !magazineButtonGripJustPressedFromOther;
    const bool thumbIndexWasDown = m_MagazineInteractionThumbIndexCurlDownPrev;
    const bool threeFingerWasDown = m_MagazineInteractionThreeFingerCurlDownPrev;
    const float thumbIndexCurlStart = std::clamp(m_MagazineInteractionThumbIndexCurlStart, 0.0f, 1.0f);
    const float thumbIndexCurlRelease = std::clamp(
        m_MagazineInteractionThumbIndexCurlRelease,
        0.0f,
        thumbIndexCurlStart);
    const float threeFingerCurlStart = std::clamp(m_MagazineInteractionThreeFingerCurlStart, 0.0f, 1.0f);
    const float threeFingerCurlRelease = std::clamp(
        m_MagazineInteractionThreeFingerCurlRelease,
        0.0f,
        threeFingerCurlStart);

    bool thumbIndexGripDown = false;
    bool threeFingerGripDown = false;
    if (magazineFingerCurlInput && magazineInteractionFingerCurlsValid)
    {
        const float thumbIndexThreshold = thumbIndexWasDown ? thumbIndexCurlRelease : thumbIndexCurlStart;
        const float threeFingerThreshold = threeFingerWasDown ? threeFingerCurlRelease : threeFingerCurlStart;
        thumbIndexGripDown =
            magazineInteractionFingerCurls[0] >= thumbIndexThreshold &&
            magazineInteractionFingerCurls[1] >= thumbIndexThreshold;
        threeFingerGripDown =
            magazineInteractionFingerCurls[2] >= threeFingerThreshold &&
            magazineInteractionFingerCurls[3] >= threeFingerThreshold &&
            magazineInteractionFingerCurls[4] >= threeFingerThreshold;
    }

    // The two-handed foregrip follows the off-hand grip with trigger
    // interactions; otherwise UpdateMagazineInteraction uses the magazine grip.
    const bool foregripSplit = triggerInteractions && magazineButtonGripInput;
    const bool foregripSplitDown = foregripSplit && offHandGripValid && offHandGripDown;
    const bool foregripSplitJustPressed = foregripSplit && offHandGripValid && offHandGripJustPressed &&
        !l4d2vr_input::ActionFrame::SuppressEdges(m_InputActionFrame.Read());
    const bool magazineGripDown = magazineButtonGripInput
        ? magazineButtonGripDown
        : (thumbIndexGripDown || threeFingerGripDown);
    const bool magazineGripJustPressed = magazineGripInputAvailable && !magazineGripRecovered &&
        !l4d2vr_input::ActionFrame::SuppressEdges(m_InputActionFrame.Read()) && (magazineButtonGripInput
        ? magazineButtonGripJustPressed
        : ((thumbIndexGripDown && !thumbIndexWasDown) ||
            (threeFingerGripDown && !threeFingerWasDown)));
    const bool supportHandDown = threeFingerGripDown;
    const bool supportHandJustPressed = magazineGripInputAvailable && !magazineGripRecovered &&
        threeFingerGripDown && !threeFingerWasDown &&
        !l4d2vr_input::ActionFrame::SuppressEdges(m_InputActionFrame.Read());
    if (magazineGripInputAvailable)
    {
        m_MagazineInteractionThumbIndexCurlDownPrev = thumbIndexGripDown;
        m_MagazineInteractionThreeFingerCurlDownPrev = threeFingerGripDown;
    }
    magazineGripInputState = magazineGripInputAvailable ? (1u | (magazineGripDown ? 2u : 0u)) : 0u;
    l4d2vr_input::GripSample::Publish(m_MagazineGripInputState, magazineGripInputState);

    const bool magazineInteractionReloadPulse = UpdateMagazineInteraction(
        localPlayer,
        magazineGripDown,
        magazineGripJustPressed,
        supportHandDown,
        supportHandJustPressed,
        allowGameplayInputOnTwoHandedGripRelease,
        foregripSplit,
        foregripSplitDown,
        foregripSplitJustPressed);
    {
        // Physical dual-pistol reload. Each gameplay hand's reload input is its
        // trigger with trigger interactions (Pavlov), else its grip; the grip
        // always takes a gun back. The triggers never fire while it runs.
        DualReloadButtons dualButtons{};
        dualButtons.release = magazineReleaseJustPressed;
        const bool rightGripRaw = m_WeaponGripPhysicalDown;
        const bool leftGripRaw = offHandGripValid && offHandGripDown;
        dualButtons.grip[0] = rightGripRaw;
        dualButtons.grip[1] = leftGripRaw;
        dualButtons.grab[0] = m_MagazineInteractionTriggerInteractions ? primaryAttackDown : rightGripRaw;
        dualButtons.grab[1] = m_MagazineInteractionTriggerInteractions ? offHandTriggerDown : leftGripRaw;
        UpdateDualPistolReload(localPlayer, dualPhysicalReload && nativeDualPistols && !isObserverOrIdle, dualButtons);
    }
    // No hand-off (2.0.6): the free hand's squeeze on the held item is the
    // foregrip / support grip only (vr_item_hand.h Ownership).
    if (MagazineInteractionOwnsGrip(true))
        m_PistolUseLeft.store(false, std::memory_order_release);
    const bool nativeAmmoReloadPulse = m_NativeAmmoReloadFallbackPulse.Update(
        UpdateNativeAmmoReloadButtonContext(localPlayer) && !isObserverOrIdle &&
        m_FirstPersonControlReady.load(std::memory_order_acquire) && !m_MouseModeEnabled &&
        !m_SuppressPlayerInput && !m_Game->m_EngineClient->IsPaused() &&
        (!m_Game->m_VguiSurface || !m_Game->m_VguiSurface->IsCursorVisible()),
        magazineReleaseJustPressed, m_MagazineInteractionSessionGeneration.load(std::memory_order_acquire),
        static_cast<uint32_t>(GetTickCount64()));
    if (MagazineInteractionOwnsGrip(true))
    {
        if (reloadFromLeftHand)
        {
            reloadButtonDown = false;
            reloadJustPressed = false;
            suppressReload = true;
        }
        if (crouchFromLeftHand)
        {
            crouchButtonDown = false;
            crouchJustPressed = false;
            suppressCrouch = true;
        }
        if (jumpFromLeftHand)
        {
            jumpButtonDown = false;
            jumpJustPressed = false;
        }
        if (secondaryAttackFromLeftHand)
        {
            secondaryAttackActive = false;
            secondaryAttackJustPressed = false;
            suppressSecondaryAttack = true;
        }
    }
    if (isObserverOrIdle)
    {
        // Avoid leaving +jump latched while spectating.
        if (m_JumpCmdOwned)
        {
            m_Game->ClientCmd_Unrestricted("-jump");
            m_JumpCmdOwned = false;
        }
    }
    else
    {
        const bool wantJump = jumpButtonDown || jumpGestureActive;
        if (wantJump && !m_JumpCmdOwned)
        {
            m_Game->ClientCmd_Unrestricted("+jump");
            m_JumpCmdOwned = true;
        }
        else if (!wantJump && m_JumpCmdOwned)
        {
            m_Game->ClientCmd_Unrestricted("-jump");
            m_JumpCmdOwned = false;
        }
    }
    const bool suppressMagazineEmptyClipAutoReload =
        !magazineInteractionReloadPulse &&
        ShouldSuppressMagazineInteractionEmptyClipAutoReload(localPlayer);
    if (suppressMagazineEmptyClipAutoReload)
    {
        reloadButtonDown = false;
        reloadJustPressed = false;
        suppressReload = true;
    }
    const bool gestureSecondaryAttackActive =
        (m_MotionGesturesEnabled && currentTime < m_SecondaryAttackGestureHoldUntil) ||
        (m_PhysicalShoveEnabled && currentTime < m_PhysicalShoveHoldUntil);

    vr::InputDigitalActionData_t flashlightActionData{};
    bool flashlightButtonDown = false;
    bool flashlightJustPressed = false;
    bool flashlightDataValid = getActionState(&m_ActionFlashlight, flashlightActionData, flashlightButtonDown, flashlightJustPressed);

    vr::InputDigitalActionData_t nonVrServerMovementToggleActionData{};
    [[maybe_unused]] bool nonVrServerMovementToggleDown = false;
    bool nonVrServerMovementToggleJustPressed = false;
    [[maybe_unused]] bool nonVrServerMovementToggleDataValid = getActionState(&m_NonVRServerMovementAngleToggle, nonVrServerMovementToggleActionData, nonVrServerMovementToggleDown, nonVrServerMovementToggleJustPressed);

    vr::InputDigitalActionData_t scopeToggleActionData{};
    [[maybe_unused]] bool scopeToggleDown = false;
    bool scopeToggleJustPressed = false;
    [[maybe_unused]] bool scopeToggleDataValid = getActionState(&m_ActionScopeToggle, scopeToggleActionData, scopeToggleDown, scopeToggleJustPressed);

    auto getWeaponSlot = [](C_WeaponCSBase* weapon) -> int
        {
            if (!weapon)
                return 1;

            switch (weapon->GetWeaponID())
            {
            case C_WeaponCSBase::WeaponID::PISTOL:
            case C_WeaponCSBase::WeaponID::MAGNUM:
            case C_WeaponCSBase::WeaponID::MELEE:
                return 2;

            case C_WeaponCSBase::WeaponID::UZI:
            case C_WeaponCSBase::WeaponID::PUMPSHOTGUN:
            case C_WeaponCSBase::WeaponID::AUTOSHOTGUN:
            case C_WeaponCSBase::WeaponID::M16A1:
            case C_WeaponCSBase::WeaponID::HUNTING_RIFLE:
            case C_WeaponCSBase::WeaponID::MAC10:
            case C_WeaponCSBase::WeaponID::SHOTGUN_CHROME:
            case C_WeaponCSBase::WeaponID::SCAR:
            case C_WeaponCSBase::WeaponID::SNIPER_MILITARY:
            case C_WeaponCSBase::WeaponID::SPAS:
            case C_WeaponCSBase::WeaponID::CHAINSAW:
            case C_WeaponCSBase::WeaponID::GRENADE_LAUNCHER:
            case C_WeaponCSBase::WeaponID::AK47:
            case C_WeaponCSBase::WeaponID::MP5:
            case C_WeaponCSBase::WeaponID::SG552:
            case C_WeaponCSBase::WeaponID::AWP:
            case C_WeaponCSBase::WeaponID::SCOUT:
            case C_WeaponCSBase::WeaponID::M60:
                return 1;
            default:
                return 0;
            }
        };

    auto togglePrimarySecondary = [&]()
        {
            if (!localPlayer)
                return;

            // Weapon_GetSlot uses 0-based slots (0=slot1/primary, 1=slot2/secondary).
            C_BaseCombatWeapon* primary = reinterpret_cast<C_BaseCombatWeapon*>(localPlayer->Weapon_GetSlot(0));
            C_BaseCombatWeapon* secondary = reinterpret_cast<C_BaseCombatWeapon*>(localPlayer->Weapon_GetSlot(1));
            C_BaseCombatWeapon* active = localPlayer->GetActiveWeapon();

            const bool havePrimary = (primary != nullptr);
            const bool haveSecondary = (secondary != nullptr);
            const bool activeIsPrimary = havePrimary && active && (active == primary);
            const bool activeIsSecondary = haveSecondary && active && (active == secondary);

            const char* targetSlotCmd = nullptr;

            if (activeIsPrimary)
            {
                // Already holding primary: swap to secondary if available.
                if (haveSecondary)
                    targetSlotCmd = "slot2";
                else
                    targetSlotCmd = "slot1";
            }
            else if (activeIsSecondary)
            {
                // Already holding secondary: swap to primary if available.
                if (havePrimary)
                    targetSlotCmd = "slot1";
                else
                    targetSlotCmd = "slot2";
            }
            else
            {
                // Holding something else (items, empty hands, etc.): prefer primary, else secondary.
                if (havePrimary)
                    targetSlotCmd = "slot1";
                else if (haveSecondary)
                    targetSlotCmd = "slot2";
            }

            if (targetSlotCmd)
                m_Game->ClientCmd_Unrestricted(targetSlotCmd);
        };

    // When quick-switch is enabled, disable legacy inventory switching entirely.
    // Quick-switch (HL:Alyx style): press/hold a bind, origin snaps to right hand, then move right hand into 4 zones.
    if (m_InventoryQuickSwitchEnabled && !m_BodyGripInventoryEnabled)
    {
        // NOTE: For selection, work in tracking-local space (relative to the camera anchor).
        // This lets the quick-switch "follow the hand" visually while still allowing you to move
        // the player with a stick without accidentally arming/selecting zones from world translation.
        const Vector trackingOrigin = m_CameraAnchor - Vector(0, 0, 64);
        const Vector rightControllerLocal = m_RightControllerPosAbs - trackingOrigin;
        // Avoid stale swallow flags if the user toggles modes.
        m_BlockReloadUntilRelease = false;
        m_BlockCrouchUntilRelease = false;

        if (!inventoryQuickSwitchDataValid)
        {
            m_InventoryQuickSwitchActive = false;
            m_InventoryQuickSwitchArmed = false;
        }

        // Start quick-switch on press (origin = right controller position at press time).
        if (inventoryQuickSwitchDataValid && inventoryQuickSwitchJustPressed)
        {
            const Vector worldUp(0.f, 0.f, 1.f);

            // Build yaw-only basis from HMD forward so zones feel consistent regardless of wrist rotation.
            Vector fwd = m_HmdForward;
            fwd.z = 0.f;
            float fwdLen = sqrtf(fwd.x * fwd.x + fwd.y * fwd.y + fwd.z * fwd.z);
            if (fwdLen < 0.001f)
            {
                fwd = Vector(1.f, 0.f, 0.f);
                fwdLen = 1.f;
            }
            fwd *= (1.f / fwdLen);

            Vector right(
                fwd.y * worldUp.z - fwd.z * worldUp.y,
                fwd.z * worldUp.x - fwd.x * worldUp.z,
                fwd.x * worldUp.y - fwd.y * worldUp.x
            );
            float rightLen = sqrtf(right.x * right.x + right.y * right.y + right.z * right.z);
            if (rightLen < 0.001f)
            {
                right = Vector(0.f, 1.f, 0.f);
                rightLen = 1.f;
            }
            right *= (1.f / rightLen);

            m_InventoryQuickSwitchOrigin = rightControllerLocal;
            m_InventoryQuickSwitchForward = fwd;
            m_InventoryQuickSwitchRight = right;
            m_InventoryQuickSwitchActive = true;
            m_InventoryQuickSwitchArmed = false;
        }

        // Release-to-cancel if still active.
        if (inventoryQuickSwitchDataValid && m_InventoryQuickSwitchActive && !inventoryQuickSwitchDown)
        {
            m_InventoryQuickSwitchActive = false;
            m_InventoryQuickSwitchArmed = false;
        }

        if (m_InventoryQuickSwitchActive)
        {
            const Vector worldUp(0.f, 0.f, 1.f);
            const float zoneRadius = m_InventoryQuickSwitchZoneRadius * m_VRScale;

            // Allow a small travel before arming to avoid instant selection if offsets are small.
            const float armDistance = 0.03f * m_VRScale;
            if (!m_InventoryQuickSwitchArmed && VectorLength(rightControllerLocal - m_InventoryQuickSwitchOrigin) > armDistance)
                m_InventoryQuickSwitchArmed = true;

            const Vector base = m_InventoryQuickSwitchOrigin
                + (m_InventoryQuickSwitchForward * (m_InventoryQuickSwitchOffset.x * m_VRScale));

            // Offsets are expressed as (forward,right,up).
            // We use one offset vector to push all zones away from the origin:
            //   - x: common forward bias (moves the whole cross forward)
            //   - y: left/right distance
            //   - z: up/down distance
            const Vector chestZone = base + (worldUp * (m_InventoryQuickSwitchOffset.z * m_VRScale));
            const Vector backZone = base - (worldUp * (m_InventoryQuickSwitchOffset.z * m_VRScale));
            const Vector leftZone = base - (m_InventoryQuickSwitchRight * (m_InventoryQuickSwitchOffset.y * m_VRScale));
            const Vector rightZone = base + (m_InventoryQuickSwitchRight * (m_InventoryQuickSwitchOffset.y * m_VRScale));

            auto inZone = [&](const Vector& zoneCenter) -> bool
                {
                    return VectorLength(rightControllerLocal - zoneCenter) <= zoneRadius;
                };

            if (m_InventoryQuickSwitchArmed)
            {
                // Mapping matches legacy inventory anchors:
                //  - Back (down): primary/secondary toggle
                //  - Left: slot3 (throwables)
                //  - Chest (up): slot4 (medkit)
                //  - Right: slot5 (pills/adrenaline)
                if (inZone(backZone))
                {
                    togglePrimarySecondary();
                    m_InventoryQuickSwitchActive = false;
                }
                else if (inZone(leftZone))
                {
                    m_Game->ClientCmd_Unrestricted("slot3");
                    m_InventoryQuickSwitchActive = false;
                }
                else if (inZone(chestZone))
                {
                    m_Game->ClientCmd_Unrestricted("slot4");
                    m_InventoryQuickSwitchActive = false;
                }
                else if (inZone(rightZone))
                {
                    m_Game->ClientCmd_Unrestricted("slot5");
                    m_InventoryQuickSwitchActive = false;
                }
            }

            if (m_DrawInventoryAnchors && m_Game->m_DebugOverlay)
            {
                auto drawZone = [&](const Vector& center, bool active)
                    {
                        int r = m_InventoryAnchorColorR;
                        int g = m_InventoryAnchorColorG;
                        int b = m_InventoryAnchorColorB;
                        int a = 180;
                        if (active)
                        {
                            r = 255; g = 255; b = 0;
                            a = 220;
                        }

                        const float box = std::max(1.0f, zoneRadius * 0.35f);
                        Vector mins(-box, -box, -box);
                        Vector maxs(box, box, box);
                        QAngle ang(0.f, 0.f, 0.f);
                        m_Game->m_DebugOverlay->AddBoxOverlay(center, mins, maxs, ang, r, g, b, a, m_LastFrameDuration * 2.0f);
                    };

                drawZone(chestZone + trackingOrigin, inZone(chestZone));
                drawZone(backZone + trackingOrigin, inZone(backZone));
                drawZone(leftZone + trackingOrigin, inZone(leftZone));
                drawZone(rightZone + trackingOrigin, inZone(rightZone));
            }
        }
    }
    else
    {
        const float gestureRange = m_InventoryGestureRange * m_VRScale;
        const float chestGestureRange = gestureRange;

        // Inventory anchors should be BODY-relative, not fully HMD-relative.
        // We build a yaw-only body basis (forward/right) from the HMD yaw, and use world up.
        // This keeps anchors stable when you look up/down or roll your head.
        const Vector worldUp(0.f, 0.f, 1.f);

        Vector invForward = m_HmdForward;
        invForward = VectorRotate(invForward, worldUp, m_RotationOffset);
        invForward.z = 0.f;
        float invFwdLen = sqrtf(invForward.x * invForward.x + invForward.y * invForward.y + invForward.z * invForward.z);
        if (invFwdLen < 0.001f)
        {
            // Fallback if forward is degenerate for any reason
            invForward = Vector(1.f, 0.f, 0.f);
            invFwdLen = 1.f;
        }
        invForward *= (1.f / invFwdLen);

        // Right = forward x up
        Vector invRight(
            invForward.y * worldUp.z - invForward.z * worldUp.y,
            invForward.z * worldUp.x - invForward.x * worldUp.z,
            invForward.x * worldUp.y - invForward.y * worldUp.x
        );
        float invRightLen = sqrtf(invRight.x * invRight.x + invRight.y * invRight.y + invRight.z * invRight.z);
        if (invRightLen < 0.001f)
        {
            invRight = Vector(0.f, 1.f, 0.f);
            invRightLen = 1.f;
        }
        invRight *= (1.f / invRightLen);

        // Anchor origin: estimate a more stable "body / pelvis" point (in body space).
        // IMPORTANT: Do NOT base this on m_HmdPosAbs, otherwise room-scale/head translation will make the anchors
        // drift around as you move your head. m_CameraAnchor is the stable player/tracking anchor.
        Vector bodyOrigin = m_CameraAnchor
            + (invForward * (m_InventoryBodyOriginOffset.x * m_VRScale))
            + (invRight * (m_InventoryBodyOriginOffset.y * m_VRScale))
            + (worldUp * (m_InventoryBodyOriginOffset.z * m_VRScale));

        if (m_BodyGripInventoryEnabled)
            GetBodyInventoryPose(bodyOrigin, invForward, invRight);

        auto buildAnchor = [&](const Vector& offsets)
            {
                return bodyOrigin
                    + (invForward * (offsets.x * m_VRScale))
                    + (invRight * (offsets.y * m_VRScale))
                    + (worldUp * (offsets.z * m_VRScale));
            };

        const Vector chestAnchor = buildAnchor(m_InventoryChestOffset);
        const Vector backAnchor = buildAnchor(m_InventoryBackOffset);
        const Vector leftWaistAnchor = buildAnchor(m_InventoryLeftWaistOffset);
        const Vector rightWaistAnchor = buildAnchor(m_InventoryRightWaistOffset);

        auto isControllerNear = [&](const Vector& controllerPos, const Vector& anchor, float range)
            {
                return VectorLength(controllerPos - anchor) <= range;
            };

        // The Pavlov holster layout replaces these legacy anchors: no debug
        // shapes and no Reload/Crouch slot switching near them.
        const bool holsterLayoutActive = m_BodyGripInventoryEnabled && m_HolsterPavlovLayoutEnabled;
        if (m_DrawInventoryAnchors && !holsterLayoutActive && m_Game->m_DebugOverlay)
        {
            // Highlight anchors when either hand is inside the region.
            const bool chestActive =
                isControllerNear(m_LeftControllerPosAbs, chestAnchor, chestGestureRange) ||
                isControllerNear(m_RightControllerPosAbs, chestAnchor, chestGestureRange);
            const bool backActive =
                isControllerNear(m_LeftControllerPosAbs, backAnchor, gestureRange) ||
                isControllerNear(m_RightControllerPosAbs, backAnchor, gestureRange);
            const bool leftWaistActive =
                isControllerNear(m_LeftControllerPosAbs, leftWaistAnchor, gestureRange) ||
                isControllerNear(m_RightControllerPosAbs, leftWaistAnchor, gestureRange);
            const bool rightWaistActive =
                isControllerNear(m_LeftControllerPosAbs, rightWaistAnchor, gestureRange) ||
                isControllerNear(m_RightControllerPosAbs, rightWaistAnchor, gestureRange);

            auto drawCircle = [&](const Vector& center, const Vector& axisA, const Vector& axisB, float range, int r, int g, int b)
                {
                    const int segments = 24;
                    const float twoPi = 6.28318530718f;
                    for (int i = 0; i < segments; ++i)
                    {
                        const float t0 = (twoPi * i) / segments;
                        const float t1 = (twoPi * (i + 1)) / segments;
                        const Vector dir0 = (axisA * std::cos(t0)) + (axisB * std::sin(t0));
                        const Vector dir1 = (axisA * std::cos(t1)) + (axisB * std::sin(t1));
                        const Vector p0 = center + (dir0 * range);
                        const Vector p1 = center + (dir1 * range);
                        m_Game->m_DebugOverlay->AddLineOverlay(p0, p1, r, g, b, true, m_LastFrameDuration * 2.0f);
                    }
                };

            auto drawAnchor = [&](const Vector& anchor, float range, bool active)
                {
                    int r = m_InventoryAnchorColorR;
                    int g = m_InventoryAnchorColorG;
                    int b = m_InventoryAnchorColorB;
                    int a = m_InventoryAnchorColorA;
                    if (active)
                    {
                        r = 255; g = 255; b = 0;
                        a = 220;
                    }

                    // Center marker box (more visible than lines in bright scenes).
                    const float box = std::max(1.0f, range * 0.15f);
                    Vector mins(-box, -box, -box);
                    Vector maxs(box, box, box);
                    QAngle ang(0.f, 0.f, 0.f);
                    m_Game->m_DebugOverlay->AddBoxOverlay(anchor, mins, maxs, ang, r, g, b, a, m_LastFrameDuration * 2.0f);

                    // Three circles to approximate a sphere (body-space axes).
                    drawCircle(anchor, invRight, invForward, range, r, g, b);
                    drawCircle(anchor, worldUp, invRight, range, r, g, b);
                    drawCircle(anchor, invForward, worldUp, range, r, g, b);
                };

            drawAnchor(chestAnchor, chestGestureRange, chestActive);
            drawAnchor(backAnchor, gestureRange, backActive);
            drawAnchor(leftWaistAnchor, gestureRange, leftWaistActive);
            drawAnchor(rightWaistAnchor, gestureRange, rightWaistActive);

            // --- Front markers (HUD-like, still world overlays) ---
            // Real anchors can be behind you or at the waist and thus out of view.
            // Draw 4 small markers in front of the player, each connected to the real anchor.
            const float hudDist = m_InventoryHudMarkerDistance * m_VRScale;
            const float hudUp = m_InventoryHudMarkerUpOffset * m_VRScale;
            const float hudSep = m_InventoryHudMarkerSeparation * m_VRScale;

            const Vector hudBase = m_HmdPosAbs + (invForward * hudDist) + (worldUp * hudUp);
            const float hudBox = std::max(1.0f, hudSep * 0.18f);
            Vector hudMins(-hudBox, -hudBox, -hudBox);
            Vector hudMaxs(hudBox, hudBox, hudBox);
            QAngle hudAng(0.f, 0.f, 0.f);

            auto drawHudMarker = [&](const Vector& markerPos, const Vector& anchorPos, bool active)
                {
                    int r = m_InventoryAnchorColorR;
                    int g = m_InventoryAnchorColorG;
                    int b = m_InventoryAnchorColorB;
                    int a = 220;
                    if (active)
                    {
                        r = 255; g = 255; b = 0;
                    }

                    m_Game->m_DebugOverlay->AddBoxOverlay(markerPos, hudMins, hudMaxs, hudAng, r, g, b, a, m_LastFrameDuration * 2.0f);
                    m_Game->m_DebugOverlay->AddLineOverlay(markerPos, anchorPos, r, g, b, true, m_LastFrameDuration * 2.0f);
                };

            // Layout: [LeftWaist][Back][Chest][RightWaist]
            drawHudMarker(hudBase + (invRight * (-1.5f * hudSep)), leftWaistAnchor, leftWaistActive);
            drawHudMarker(hudBase + (invRight * (-0.5f * hudSep)), backAnchor, backActive);
            drawHudMarker(hudBase + (invRight * (0.5f * hudSep)), chestAnchor, chestActive);
            drawHudMarker(hudBase + (invRight * (1.5f * hudSep)), rightWaistAnchor, rightWaistActive);
        }

        // --- Inventory switching: use SteamVR-bound buttons (Reload / Crouch) instead of RAW physical GRIP ---
        // Press reload/crouch while your controller is near an inventory anchor to switch items.
        // When consumed, we also swallow the button until release so it won't also reload/duck.
        auto triggerInventoryAtPos = [&](const Vector& controllerPos) -> bool
            {
                if (holsterLayoutActive)
                    return false;
                const bool nearBack = isControllerNear(controllerPos, backAnchor, gestureRange);
                const bool nearChest = isControllerNear(controllerPos, chestAnchor, chestGestureRange);
                const bool nearLeftWaist = isControllerNear(controllerPos, leftWaistAnchor, gestureRange);
                const bool nearRightWaist = isControllerNear(controllerPos, rightWaistAnchor, gestureRange);

                if (!(nearBack || nearChest || nearLeftWaist || nearRightWaist))
                    return false;

                if (nearBack)
                {
                    togglePrimarySecondary();
                    return true;
                }
                if (nearLeftWaist)
                {
                    m_Game->ClientCmd_Unrestricted("slot3");
                    return true;
                }
                if (nearChest)
                {
                    m_Game->ClientCmd_Unrestricted("slot4");
                    return true;
                }
                if (nearRightWaist)
                {
                    m_Game->ClientCmd_Unrestricted("slot5");
                    return true;
                }
                return false;
            };

        auto triggerInventoryFromOrigin = [&](vr::VRInputValueHandle_t origin) -> bool
            {
                if (originMatchesRole(origin, gameplayRightRole))
                    return triggerInventoryAtPos(m_RightControllerPosAbs);
                if (originMatchesRole(origin, gameplayLeftRole))
                    return triggerInventoryAtPos(m_LeftControllerPosAbs);

                // If origin can't be resolved, check both hands (prefer right).
                if (triggerInventoryAtPos(m_RightControllerPosAbs))
                    return true;
                return triggerInventoryAtPos(m_LeftControllerPosAbs);
            };

        if (reloadDataValid && m_BlockReloadUntilRelease)
        {
            if (reloadActionData.bState)
            {
                reloadButtonDown = false;
                reloadJustPressed = false;
            }
            else
            {
                m_BlockReloadUntilRelease = false;
            }
        }

        if (crouchDataValid && m_BlockCrouchUntilRelease)
        {
            if (crouchActionData.bState)
            {
                crouchButtonDown = false;
                crouchJustPressed = false;
            }
            else
            {
                m_BlockCrouchUntilRelease = false;
            }
        }

        if (m_BodyGripInventoryEnabled && m_HolsterPavlovLayoutEnabled)
        {
            const bool gripActive = (weaponGripInputState & 1u) != 0u;
            const bool gripDown = gripActive && (weaponGripInputState & 2u) != 0u;
            const bool ready = localPlayer && !isObserverOrIdle &&
                !m_SuppressPlayerInput && m_FirstPersonControlReady.load(std::memory_order_acquire) &&
                !m_RenderPlayerIncap.load(std::memory_order_relaxed) &&
                !m_RenderPlayerControlledBySI.load(std::memory_order_relaxed) &&
                !DualReloadActive();   // a dual reload owns both hands' grips

            std::uint32_t occupiedMask = 0u;
            int activeSlot = -1;
            if (localPlayer)
            {
                C_BaseCombatWeapon* const active = localPlayer->GetActiveWeapon();
                for (int slot = 0; slot < l4d2vr_holster::kZoneCount; ++slot)
                {
                    void* const weapon = localPlayer->Weapon_GetSlot(slot);
                    if (!weapon)
                        continue;
                    occupiedMask |= 1u << slot;
                    if (weapon == active)
                        activeSlot = slot;
                }
            }

            l4d2vr_holster::BodyFrame frame{};
            const bool frameValid = GetHolsterBodyFrame(frame);
            // Empty hands: a stowed active weapon hangs on the body, so no hand
            // holds anything (UpdateChestSling lets a hand take it back).
            const bool activeStowed = activeSlot >= 0 && StowedSlot() == activeSlot;
            const int heldSlot = activeStowed ? -1 : activeSlot;
            // 2.0.14 (pavlov layout): the sidearm's hip is no magazine pouch
            // while the sidearm hangs there.
            m_PavlovSidearmOnBody.store((occupiedMask & 2u) != 0u && heldSlot != 1, std::memory_order_release);
            // 2.0.15 (s15 bug 3): a shell-fed gun in the hand takes its shells
            // from the shell pouch (centre chest), not the magazine pouch.
            {
                C_BaseCombatWeapon* const held = localPlayer && heldSlot >= 0 ? localPlayer->GetActiveWeapon() : nullptr;
                m_HolsterLayout.shellPouchActive = held && l4d2vr_reload_rules::IsShellFed(
                    static_cast<int>(reinterpret_cast<C_WeaponCSBase*>(held)->GetWeaponID()));
            }
            // The active item is in the hand (or stowed, taken back by
            // UpdateChestSling): only the other occupied slots are drawn here.
            const std::uint32_t drawableMask =
                activeSlot >= 0 ? (occupiedMask & ~(1u << activeSlot)) : occupiedMask;
            l4d2vr_holster::GrabInput grabInput{};
            grabInput.ready = ready && frameValid;
            grabInput.gripDown = gripDown;
            grabInput.activeSlot = heldSlot;
            grabInput.occupiedMask = occupiedMask;
            // 2.0.15 (s15 #3): Classic holsters only select (no put-back on release).
            grabInput.selectOnly = ClassicGameplayActive();
            // 2.0.9: the items hanging on the body are grabbed anywhere on them.
            RefreshHolsterBodyItems(ready ? localPlayer : nullptr);
            const l4d2vr_holster::BodyItems* const rightItems = HolsterBodyItemsFor(false);
            const l4d2vr_holster::BodyItems* const leftItems = HolsterBodyItemsFor(true);
            if (frameValid)
            {
                grabInput.handZone = l4d2vr_holster::FindZone(frame, m_HolsterLayout,
                    m_RightControllerPosAbs, drawableMask, nullptr, rightItems, nullptr, m_HolsterHoverZone[1]);
                // Nearest grab wins (Forefront / Pavlov): a stowed item nearer to
                // the hand than an overlapping holster (the sling handle sits by
                // the hip) is taken back by UpdateChestSling, not passed over.
                if (activeStowed && grabInput.handZone != l4d2vr_holster::Zone::None &&
                    HandAtStowedItem(frame, m_RightControllerPosAbs, drawableMask, rightItems))
                    grabInput.handZone = l4d2vr_holster::Zone::None;
                // 2.0.14 (pavlov layout, Physical): the sidearm goes on either hip
                // (Pavlov's two Holsters slots): a hand holding it inside the
                // other hip's capsule makes that hip its holster.
                if (heldSlot == 1 && m_HolsterLayout.pavlovHips)
                {
                    bool offSide = m_HolsterLayout.secondaryOffHip;
                    const float hipDistance = l4d2vr_holster::SidearmHipDistanceMeters(frame, m_HolsterLayout,
                        m_RightControllerPosAbs, offSide);
                    if (hipDistance <= l4d2vr_holster::HipCapsuleReachMeters(m_HolsterLayout) &&
                        offSide != m_HolsterLayout.secondaryOffHip)
                    {
                        m_PavlovSidearmOffHip = offSide;
                        m_HolsterLayout.secondaryOffHip = offSide;
                        Game::logMsg("[VR][Holster] sidearm holster: %s hip", offSide ? "off-hand" : "dominant");
                    }
                }
                // The held item's own holster takes it back when the hand is in
                // its grab volume (Forefront: the item returns to its slot).
                const bool inOwnVolume = heldSlot >= 0 && l4d2vr_holster::HandInHolsterVolume(frame,
                    m_HolsterLayout, static_cast<l4d2vr_holster::Zone>(heldSlot), m_RightControllerPosAbs,
                    occupiedMask);
                grabInput.ownZoneUnderHand = inOwnVolume
                    ? static_cast<l4d2vr_holster::Zone>(heldSlot)
                    : l4d2vr_holster::FindZone(frame, m_HolsterLayout, m_RightControllerPosAbs, 0x1Fu);
                // 2.0.11: inside its own holster's grab volume the held item goes
                // back there; another item whose body reaches into that volume
                // (the slung rifle across the hip) is taken only outside it.
                if (l4d2vr_holster::OwnHolsterWins(inOwnVolume, grabInput.handZone))
                    grabInput.handZone = l4d2vr_holster::Zone::None;
            }
            l4d2vr_holster::Zone zoneBeforeEmptyRule = l4d2vr_holster::Zone::None;
            // 2.0.12 (review s12 7a, G1; Pavlov / Forefront): only an empty hand
            // takes from the body. A hand that holds an item (or a carried prop)
            // sees no other holster: no draw, no glow, no swap, no hover tick;
            // its own holster still takes its item back.
            {
                const bool carryingOther = localPlayer && activeSlot < 0 && localPlayer->GetActiveWeapon() != nullptr;
                grabInput.handEmpty = !m_HolsterGrabRequiresEmptyHand || (heldSlot < 0 && !carryingOther);
                zoneBeforeEmptyRule = grabInput.handZone;
                if (!grabInput.handEmpty)
                    grabInput.handZone = l4d2vr_holster::Zone::None;
            }
            m_HolsterHoverZone[1] = grabInput.handZone;

            if (l4d2vr_selftest::Get().active.load(std::memory_order_acquire))
            {
                static uint64_t s_LastHolsterDiagMs = 0;
                const uint64_t nowMs = GetTickCount64();
                if (nowMs - s_LastHolsterDiagMs >= 1000u)
                {
                    s_LastHolsterDiagMs = nowMs;
                    char distances[96] = {};
                    int length = 0;
                    for (int zone = 0; frameValid && zone < l4d2vr_holster::kZoneCount; ++zone)
                    {
                        const Vector center = l4d2vr_holster::ZoneCenterWorld(frame, m_HolsterLayout,
                            static_cast<l4d2vr_holster::Zone>(zone));
                        length += std::snprintf(distances + length, sizeof(distances) - length, " %.2f",
                            (center - m_RightControllerPosAbs).Length() / (std::max)(1.0f, m_VRScale));
                    }
                    Game::logMsg("[VR][SelfTest] holster: ready=%d frame=%d grip=%d/%d zone=%d active=%d occupied=0x%X distances(m)=%s",
                        ready ? 1 : 0, frameValid ? 1 : 0, gripActive ? 1 : 0, gripDown ? 1 : 0,
                        static_cast<int>(grabInput.handZone), activeSlot, occupiedMask, distances);
                }
            }
            {
                // One line per grip press: where the hand was in the body frame
                // and what the holsters saw (helps tune zones from real reaches).
                static bool s_PrevHolsterGripDown = false;
                if (gripDown && !s_PrevHolsterGripDown)
                {
                    LogHolsterGripPress(false, frameValid ? &frame : nullptr, m_RightControllerPosAbs, ready,
                        static_cast<int>(grabInput.handZone), activeSlot);
                    // 2.0.15: why the press takes nothing.
                    const bool inOwn = frameValid && heldSlot >= 0 &&
                        grabInput.ownZoneUnderHand == static_cast<l4d2vr_holster::Zone>(heldSlot);
                    const l4d2vr_item_hand::PressRefusal why = l4d2vr_item_hand::ClassifyPress(ready, frameValid,
                        grabInput.handEmpty, static_cast<int>(zoneBeforeEmptyRule), inOwn);
                    if (why != l4d2vr_item_hand::PressRefusal::None)
                        Game::logMsg("[VR][Holster] item hand press (held slot%d, holster under the hand slot%d): no take: %s",
                            heldSlot + 1, static_cast<int>(zoneBeforeEmptyRule) + 1, l4d2vr_item_hand::PressRefusalName(why));
                }
                s_PrevHolsterGripDown = gripDown;
            }
            m_HolsterHandOverOtherZone.store(frameValid && grabInput.handZone != l4d2vr_holster::Zone::None,
                std::memory_order_release);
            m_HolsterHandInOwnZone.store(frameValid && heldSlot >= 0 &&
                grabInput.ownZoneUnderHand == static_cast<l4d2vr_holster::Zone>(heldSlot), std::memory_order_release);
            // 2.0.14: the hand that holds an item is over another holster (a
            // put-away there fails: the item stays, Pavlov PutFailure cue).
            m_HolsterHandOverWrongZone.store(frameValid && heldSlot >= 0 &&
                grabInput.ownZoneUnderHand != l4d2vr_holster::Zone::None &&
                grabInput.ownZoneUnderHand != static_cast<l4d2vr_holster::Zone>(heldSlot), std::memory_order_release);
            const l4d2vr_holster::GrabOutput grab = m_HolsterGrab.Update(grabInput);
            UpdateChestSling(localPlayer, ready, frameValid ? &frame : nullptr, drawableMask, m_WeaponGripPhysicalDown,
                grab.selectSlot >= 0 || grab.holsterTo >= 0 || grab.putAwaySlot >= 0 ||
                    grabInput.handZone != l4d2vr_holster::Zone::None);
            {
                // Glow: the item the hand would draw, or the stowed item it would
                // take back (either hand).
                int highlight = grabInput.handZone != l4d2vr_holster::Zone::None
                    ? l4d2vr_holster::SlotIndex(grabInput.handZone) : -1;
                if (highlight < 0 && activeStowed && frameValid)
                {
                    const std::uint32_t mask = drawableMask | (1u << activeSlot);
                    const auto stowedZone = static_cast<l4d2vr_holster::Zone>(activeSlot);
                    if (HandAtStowedItem(frame, m_RightControllerPosAbs, drawableMask, rightItems) ||
                        HandAtStowedItem(frame, m_LeftControllerPosAbs, drawableMask, leftItems) ||
                        l4d2vr_holster::FindZone(frame, m_HolsterLayout, m_RightControllerPosAbs, mask, nullptr, rightItems) == stowedZone ||
                        l4d2vr_holster::FindZone(frame, m_HolsterLayout, m_LeftControllerPosAbs, mask, nullptr, leftItems) == stowedZone)
                        highlight = activeSlot;
                }
                m_HolsterHighlightSlot.store(highlight, std::memory_order_release);
            }
            {
                // 2.0.9 grab hover (vr_grab_hover.h): one light tick when a free
                // hand first touches an item it can take, anywhere on it (the
                // stowed item too), with hysteresis so the edge never chatters.
                // The gun parts (foregrip, bolt, magazines, pouch) tick from the
                // magazine interaction (UpdateMagazineInteraction). A hand that
                // holds an item feels its own holster instead (the put-away cue,
                // HolsterHoverHapticAmplitude).
                const std::uint64_t hoverNowMs = GetTickCount64();
                const std::uint32_t hoverMask = drawableMask | (activeStowed ? (1u << activeSlot) : 0u);
                const uint32_t supportGripState = m_PistolOffhandGripState.load(std::memory_order_acquire);
                const bool leftFree = !leftHeldPistol && !dualPistolsActive && !m_VrHandsTwoHandedGripActive &&
                    !MagazineInteractionOwnsGrip(true) && !IsMagazineInteractionLeftHandActive() &&
                    (supportGripState & 3u) != 3u;
                const bool rightFree = heldSlot < 0 && !m_WeaponGripPhysicalDown;
                for (int side = 0; side < 2; ++side)
                {
                    const bool gameplayLeft = side == 0;
                    const Vector& hand = gameplayLeft ? m_LeftControllerPosAbs : m_RightControllerPosAbs;
                    const l4d2vr_holster::BodyItems* const items = gameplayLeft ? leftItems : rightItems;
                    const bool physicalLeft = IsGameplayHandLeftPhysical(gameplayLeft);
                    int key = 0;
                    float over = std::numeric_limits<float>::infinity();
                    if (ready && frameValid)
                    {
                        const l4d2vr_holster::Zone zone = l4d2vr_holster::FindZone(frame, m_HolsterLayout, hand,
                            hoverMask, nullptr, items, nullptr, m_HolsterHoverZone[side]);
                        if (gameplayLeft)
                            m_HolsterHoverZone[0] = (gameplayLeft ? leftFree : rightFree) ? zone : l4d2vr_holster::Zone::None;
                        key = zone != l4d2vr_holster::Zone::None ? l4d2vr_holster::SlotIndex(zone) + 1 : 0;
                        const int latched = GrabHoverLatchedKey(physicalLeft, l4d2vr_grab_hover::Source::Holster);
                        if (latched > 0 && latched <= l4d2vr_holster::kZoneCount)
                            over = l4d2vr_holster::GrabScoreMeters(frame, m_HolsterLayout,
                                static_cast<l4d2vr_holster::Zone>(latched - 1), hand, items);
                    }
                    if (GrabHoverUpdate(physicalLeft, l4d2vr_grab_hover::Source::Holster, key, over,
                            gameplayLeft ? leftFree : rightFree))
                    {
                        ++(gameplayLeft ? m_HolsterLeftHoverPulseCount : m_HolsterHoverPulseCount);
                        Game::logMsg("[VR][GrabHover] %s hand touches slot%d", gameplayLeft ? "support" : "item", key);
                    }
                }
                // 2.0.11: the put-away cue goes through the grab-hover latch and
                // gate (exit margin, exit delay, rate limit), so a hand resting at
                // the holster edge or a head turn does not re-fire it.
                {
                    const l4d2vr_holster::Zone ownZone = (ready && frameValid && heldSlot >= 0 &&
                        grabInput.ownZoneUnderHand == static_cast<l4d2vr_holster::Zone>(heldSlot))
                        ? grabInput.ownZoneUnderHand : l4d2vr_holster::Zone::None;
                    const bool itemLeft = IsGameplayHandLeftPhysical(false);
                    const int hand = itemLeft ? 0 : 1;
                    const int src = static_cast<int>(l4d2vr_grab_hover::Source::OwnHolster);
                    const int key = ownZone != l4d2vr_holster::Zone::None ? l4d2vr_holster::SlotIndex(ownZone) + 1 : 0;
                    float over = std::numeric_limits<float>::infinity();
                    const int latched = m_GrabHoverLatch[hand][src].Key();
                    if (ready && frameValid && heldSlot >= 0 && latched == heldSlot + 1)
                    {
                        float distance = 1.0e9f;
                        l4d2vr_holster::HandFitsZone(frame, m_HolsterLayout, static_cast<l4d2vr_holster::Zone>(heldSlot),
                            m_RightControllerPosAbs, distance, true);
                        if (distance < 1.0e8f)
                            over = distance - l4d2vr_holster::ZoneReachMeters(m_HolsterLayout,
                                static_cast<l4d2vr_holster::Zone>(heldSlot));
                    }
                    // The other physical hand's latch for this source is idle.
                    m_GrabHoverLatch[1 - hand][src].Reset();
                    // The physical squeeze, not the toggled grip: a hand that keeps
                    // an item (toggle grips) still feels its holster.
                    l4d2vr_grab_hover::Settings settings{};
                    const std::uint64_t ownNowMs = GetTickCount64();
                    if (m_GrabHoverLatch[hand][src].Update(key, over, !m_WeaponGripPhysicalDown, ownNowMs, settings) &&
                        m_HolsterHoverHapticAmplitude > 0.0f && m_GrabHoverGate[hand].Allow(ownNowMs, settings))
                    {
                        // 2.0.14 (pavlov layout, Physical): Pavlov's InteractBegin
                        // pulse (0.27 for 100 ms, 0.08 for 100 ms).
                        if (m_HolsterLayout.pavlovHips && PhysicalGameplayActive())
                            PlayPavlovHaptic(itemLeft, l4d2vr_pavlov_feel::Effect::GenericPulse);
                        else
                            TriggerPhysicalHandHapticPulse(itemLeft, 0.045f, 160.0f, m_HolsterHoverHapticAmplitude, 1);
                        ++m_HolsterHoverPulseCount;
                        Game::logMsg("[VR][Holster] held item over its own holster slot%d pulse=%.2f",
                            key, m_HolsterHoverHapticAmplitude);
                    }
                }
            }

            static const char* kSlotCommands[] = { "slot1", "slot2", "slot3", "slot4", "slot5" };
            // "use <class>" switches directly; "slotN" goes through the HUD's
            // weapon selection, which ignores input while a UI owns the cursor.
            // 2.0.12 (review s12 G4): a draw the game refuses (an empty primary, the
            // grenade launcher at 0/0) used to leave the instant-draw state armed
            // with no feedback. Watch each draw for 300 ms: no switch -> a short
            // double buzz, one log line, the pending draw cleared, and a hand that
            // changed for that draw gets its item back (no hand switching).
            {
                const uint64_t watchNowMs = GetTickCount64();
                if (m_HolsterDrawWatchSlot >= 0)
                {
                    if (activeSlot == m_HolsterDrawWatchSlot)
                        m_HolsterDrawWatchSlot = -1;
                    else if (watchNowMs - m_HolsterDrawWatchMs > 300u)
                    {
                        // 2.0.15: say why. L4D2 does not deploy a firearm with an
                        // empty clip and no reserve: tell the player in the headset.
                        int refusedId = 0, refusedClip = -1, refusedReserve = -1;
                        C_WeaponCSBase* const refused = localPlayer
                            ? static_cast<C_WeaponCSBase*>(localPlayer->Weapon_GetSlot(m_HolsterDrawWatchSlot)) : nullptr;
                        if (refused)
                        {
                            refusedId = static_cast<int>(refused->GetWeaponID());
                            int ammoType = -1;
                            if (!SafeReadInt(reinterpret_cast<const unsigned char*>(refused), kClip1Offset, refusedClip))
                                refusedClip = -1;
                            if (SafeReadInt(reinterpret_cast<const unsigned char*>(refused), kPrimaryAmmoTypeOffset, ammoType) &&
                                ammoType >= 0 && ammoType < 32 &&
                                !SafeReadInt(reinterpret_cast<const unsigned char*>(localPlayer),
                                    kAmmoArrayOffset + ammoType * static_cast<int>(sizeof(int)), refusedReserve))
                                refusedReserve = -1;
                        }
                        const bool infiniteAmmo = m_Game && m_Game->GetConVarIntDirect("sv_infinite_ammo", -1) > 0;
                        const bool outOfAmmo = l4d2vr_reload_rules::DrawRefusedOutOfAmmo(refusedId, refusedClip,
                            refusedReserve, infiniteAmmo);
                        Game::logMsg("[VR][Holster] draw of slot%d refused by the game (active slot%d, weaponId=%d clip=%d reserve=%d%s): cleared",
                            m_HolsterDrawWatchSlot + 1, activeSlot + 1, refusedId, refusedClip, refusedReserve,
                            outOfAmmo ? ", out of ammo" : "");
                        if (outOfAmmo)
                            ShowHudNotice(std::string(l4d2vr_reload_rules::WeaponDisplayName(refusedId)) + " is out of ammo");
                        TriggerPhysicalHandHapticPulse(m_HolsterDrawWatchPhysicalLeft, 0.015f, 60.0f, 0.25f, 2);
                        m_HolsterInstantDrawUntilMs.store(0u, std::memory_order_release);
                        m_HolsterInstantDrawSlot.store(-1, std::memory_order_release);
                        if (m_HolsterDrawWatchHandChanged && ItemHandIsPhysicalLeft() != m_HolsterDrawWatchPrevLeft &&
                            !m_ItemHandSwitch.Pending())
                        {
                            m_ItemHandAdoptHeld = m_HolsterDrawWatchPrevHeld;
                            RequestItemHand(m_HolsterDrawWatchPrevLeft, l4d2vr_item_hand::Reason::DrawCancel);
                        }
                        m_HolsterDrawRefusedCount.fetch_add(1u, std::memory_order_acq_rel);
                        m_HolsterDrawWatchSlot = -1;
                    }
                }
            }
            {
                // 2.0.15 (s15 bug 1): the free hand's draw landed: the drawn item
                // goes to that hand now (it adopts the squeeze, held), the item
                // that was in the other hand stays in its holster. A refused
                // draw moved nothing, so nothing has to come back.
                const uintptr_t activeTag = localPlayer ? reinterpret_cast<uintptr_t>(localPlayer->GetActiveWeapon()) : 0u;
                const int freeSlot = m_FreeHandDraw.Slot();
                const bool freeLeft = m_FreeHandDraw.PhysicalLeft();
                switch (m_FreeHandDraw.Update(ready ? activeSlot : -1, ready ? activeTag : 0u, GetTickCount64()))
                {
                case l4d2vr_item_hand::FreeDraw::Result::Landed:
                    m_ItemHandAdoptHeld = true;
                    RequestItemHand(freeLeft, l4d2vr_item_hand::Reason::FreeHandDraw);
                    m_ItemOwners.Note(freeSlot, freeLeft);
                    // The grab state belonged to the old item in the other hand.
                    m_HolsterGrab.Reset();
                    Game::logMsg("[VR][Holster] free-hand draw of slot%d landed: it goes to the %s hand",
                        freeSlot + 1, freeLeft ? "left" : "right");
                    break;
                case l4d2vr_item_hand::FreeDraw::Result::Refused:
                    Game::logMsg("[VR][Holster] free-hand draw of slot%d did not land (active slot%d): nothing moved",
                        freeSlot + 1, activeSlot + 1);
                    break;
                default:
                    break;
                }
            }
            auto watchDraw = [&](int slot, bool physicalLeft)
                {
                    const uint64_t watchNowMs = GetTickCount64();
                    // A free-hand draw moved the item hand within the last moment.
                    const bool handChanged = m_ItemHandFreeDrawPending &&
                        watchNowMs - m_ItemHandFreeDrawMs < 500u;
                    m_HolsterDrawWatchHandChanged = handChanged;
                    if (handChanged)
                    {
                        m_HolsterDrawWatchPrevLeft = m_ItemHandFreeDrawPrevLeft;
                        m_HolsterDrawWatchPrevHeld = m_ItemHandFreeDrawPrevHeld;
                    }
                    m_ItemHandFreeDrawPending = false;
                    m_HolsterDrawWatchSlot = slot;
                    m_HolsterDrawWatchMs = watchNowMs;
                    m_HolsterDrawWatchPhysicalLeft = physicalLeft;
                };
            auto selectInventorySlot = [&](int slot)
                {
                    C_WeaponCSBase* const weapon = localPlayer
                        ? static_cast<C_WeaponCSBase*>(localPlayer->Weapon_GetSlot(slot)) : nullptr;
                    const char* const weaponClass = weapon
                        ? l4d2vr_holster::WeaponClassForId(static_cast<int>(weapon->GetWeaponID())) : nullptr;
                    if (weaponClass)
                    {
                        char command[64];
                        std::snprintf(command, sizeof(command), "use %s", weaponClass);
                        m_Game->ClientCmd_Unrestricted(command);
                    }
                    else
                    {
                        m_Game->ClientCmd_Unrestricted(kSlotCommands[slot]);
                    }
                };
            if (m_LeftHolsterRequestSlot >= 0)
            {
                const int slot = m_LeftHolsterRequestSlot;
                m_LeftHolsterRequestSlot = -1;
                // Classic: a squeeze at the active item's own holster selects it
                // (nothing to do), it does not switch to another slot.
                const int target = (ready && slot == activeSlot)
                    ? (ClassicGameplayActive() ? -1 : l4d2vr_holster::GrabFsm::NextSlotAfterHolster(slot, occupiedMask))
                    : (ready ? slot : -1);
                if (target >= 0 && target < l4d2vr_holster::kZoneCount && target != activeSlot)
                {
                    if (m_HolsterGrabHapticAmplitude > 0.0f)
                        HolsterTakePutHaptic(IsGameplayHandLeftPhysical(true), 0.03f, 120.0f, m_HolsterGrabHapticAmplitude);
                    if (m_HolsterInstantDraw)
                    {
                        m_HolsterInstantDrawSlot.store(target, std::memory_order_release);
                        m_HolsterInstantDrawUntilMs.store(GetTickCount64() + 1500u, std::memory_order_release);
                    }
                    m_BodyGripSelectionSerial.fetch_add(1u, std::memory_order_release);
                    const bool freeDraw = m_FreeHandDraw.Slot() == target;
                    if (freeDraw)
                        NoteHolsterDrawRequest(target, localPlayer->Weapon_GetSlot(target)
                            ? reinterpret_cast<uintptr_t>(localPlayer->Weapon_GetSlot(target)) : 0u, true);
                    selectInventorySlot(target);
                    // A refused free-hand draw buzzes the hand that squeezed.
                    watchDraw(target, freeDraw ? m_FreeHandDraw.PhysicalLeft() : IsGameplayHandLeftPhysical(false));
                    Game::logMsg("[VR][Holster] off-hand %s slot=%d -> slot=%d",
                        freeDraw ? "draw" : (slot == activeSlot ? "holstered" : "swap"), slot + 1, target + 1);
                }
                else if (m_FreeHandDraw.Active())
                {
                    Game::logMsg("[VR][Holster] free-hand draw of slot%d not sent (ready=%d active slot%d)",
                        slot + 1, ready ? 1 : 0, activeSlot + 1);
                    m_FreeHandDraw.Cancel();
                }
            }
            if (grab.selectSlot >= 0 && grab.selectSlot < l4d2vr_holster::kZoneCount)
            {
                // 2.0.12 (G4): the watchdog reports a draw the game refuses.
                NoteHolsterDrawRequest(grab.selectSlot, localPlayer && localPlayer->Weapon_GetSlot(grab.selectSlot)
                    ? reinterpret_cast<uintptr_t>(localPlayer->Weapon_GetSlot(grab.selectSlot)) : 0u, false);
                if (m_HolsterGrabHapticAmplitude > 0.0f)
                    HolsterTakePutHaptic(IsGameplayHandLeftPhysical(false), 0.03f, 120.0f, m_HolsterGrabHapticAmplitude);
                if (m_HolsterInstantDraw)
                {
                    m_HolsterInstantDrawSlot.store(grab.selectSlot, std::memory_order_release);
                    m_HolsterInstantDrawUntilMs.store(GetTickCount64() + 1500u, std::memory_order_release);
                }
                m_BodyGripSelectionSerial.fetch_add(1u, std::memory_order_release);
                m_GripDrawSerial.fetch_add(1u, std::memory_order_release);
                selectInventorySlot(grab.selectSlot);
                watchDraw(grab.selectSlot, IsGameplayHandLeftPhysical(false));
                Game::logMsg("[VR][Holster] grip draw slot=%d", grab.selectSlot + 1);
            }
            if (grab.putAwaySlot >= 0 && grab.putAwaySlot == activeSlot && m_HolsterEmptyHands && localPlayer)
            {
                // Forefront / Pavlov: putting the item away leaves the hand empty.
                // L4D2 keeps it the active weapon, hidden on the body (stowed).
                if (m_HolsterGrabHapticAmplitude > 0.0f)
                    HolsterTakePutHaptic(IsGameplayHandLeftPhysical(false), 0.02f, 90.0f, m_HolsterGrabHapticAmplitude * 0.7f);
                StowActiveWeapon(reinterpret_cast<uintptr_t>(localPlayer->GetActiveWeapon()), activeSlot,
                    "put away in its holster");
                Game::logMsg("[VR][Holster] holstered slot=%d -> empty hand", activeSlot + 1);
            }
            else if (grab.holsterTo >= 0 && grab.holsterTo < l4d2vr_holster::kZoneCount)
            {
                if (m_HolsterGrabHapticAmplitude > 0.0f)
                    HolsterTakePutHaptic(IsGameplayHandLeftPhysical(false), 0.02f, 90.0f, m_HolsterGrabHapticAmplitude * 0.7f);
                if (m_HolsterInstantDraw)
                {
                    m_HolsterInstantDrawSlot.store(grab.holsterTo, std::memory_order_release);
                    m_HolsterInstantDrawUntilMs.store(GetTickCount64() + 1500u, std::memory_order_release);
                }
                m_BodyGripSelectionSerial.fetch_add(1u, std::memory_order_release);
                selectInventorySlot(grab.holsterTo);
                Game::logMsg("[VR][Holster] holstered slot=%d -> slot=%d", activeSlot + 1, grab.holsterTo + 1);
            }
            UpdateHolsterRenderSnapshot(ready ? localPlayer : nullptr, activeSlot);
            // Audit s15: log-only ownership invariants ([VR][Invariant]).
            UpdateOwnershipInvariants(localPlayer, ready, frameValid ? &frame : nullptr, activeSlot, occupiedMask,
                offHandGripValid && offHandGripData.bState);
            {
                // Holster render producer: why the snapshot is (not) filled.
                const bool controlReady = m_FirstPersonControlReady.load(std::memory_order_acquire);
                const bool incap = m_RenderPlayerIncap.load(std::memory_order_relaxed);
                const bool pinned = m_RenderPlayerControlledBySI.load(std::memory_order_relaxed);
                const std::uint64_t key =
                    (ready ? 1u : 0u) | (localPlayer ? 2u : 0u) | (isObserverOrIdle ? 4u : 0u) |
                    (m_SuppressPlayerInput ? 8u : 0u) | (controlReady ? 16u : 0u) | (incap ? 32u : 0u) |
                    (pinned ? 64u : 0u) | (frameValid ? 128u : 0u) | (m_HolsterItemsVisible ? 256u : 0u) |
                    (static_cast<std::uint64_t>(occupiedMask) << 16) |
                    (static_cast<std::uint64_t>(activeSlot + 1) << 24);
                static l4d2vr_holster::DiagPacer s_HolsterDrawProducerDiag;
                if (s_HolsterDrawProducerDiag.Due(GetTickCount64(), key, 2000u, 10000u))
                {
                    HolsterRenderSnapshot published{};
                    GetHolsterRenderSnapshot(published);
                    Game::logMsg("[VR][HolsterDraw] producer: ready=%d (player=%d observerOrIdle=%d suppressInput=%d controlReady=%d incap=%d pinned=%d) visible=%d frame=%d active=slot%d occupied=0x%X published=%d serial=%u",
                        ready ? 1 : 0, localPlayer ? 1 : 0, isObserverOrIdle ? 1 : 0, m_SuppressPlayerInput ? 1 : 0,
                        controlReady ? 1 : 0, incap ? 1 : 0, pinned ? 1 : 0, m_HolsterItemsVisible ? 1 : 0,
                        frameValid ? 1 : 0, activeSlot + 1, occupiedMask, published.count, published.serial);
                }
            }
        }
        else if (m_BodyGripInventoryEnabled)
        {
            static l4d2vr_physical::ContactLatch bodyGrip;
            const bool gripActive = (weaponGripInputState & 1u) != 0u;
            const bool gripDown = (weaponGripInputState & 2u) != 0u;
            const bool ready = localPlayer && !isObserverOrIdle &&
                !m_SuppressPlayerInput && m_FirstPersonControlReady.load(std::memory_order_acquire) &&
                !m_RenderPlayerIncap.load(std::memory_order_relaxed) &&
                !m_RenderPlayerControlledBySI.load(std::memory_order_relaxed);
            const Vector utilityAnchor = chestAnchor + invRight * ((m_LeftHanded ? -0.16f : 0.16f) * m_VRScale);
            const Vector primaryAnchor = m_LeftHanded
                ? buildAnchor(Vector(m_InventoryBackOffset.x, -m_InventoryBackOffset.y, m_InventoryBackOffset.z))
                : backAnchor;
            const Vector anchors[] = { primaryAnchor,
                m_LeftHanded ? leftWaistAnchor : rightWaistAnchor,
                m_LeftHanded ? rightWaistAnchor : leftWaistAnchor, chestAnchor, utilityAnchor };
            int selected = -1;
            float nearest = gestureRange;
            for (int slot = 0; slot < 5; ++slot)
            {
                const float distance = VectorLength(m_RightControllerPosAbs - anchors[slot]);
                if (std::isfinite(distance) && distance < nearest)
                {
                    nearest = distance;
                    selected = slot;
                }
            }
            if (bodyGrip.Update(ready && gripActive, gripDown, selected >= 0))
            {
                static const char* commands[] = { "slot1", "slot2", "slot3", "slot4", "slot5" };
                m_BodyGripSelectionSerial.fetch_add(1u, std::memory_order_release);
                m_Game->ClientCmd_Unrestricted(commands[selected]);
                Game::logMsg("[VR][BodyInventory] grip draw slot=%d distance=%.3fm", selected + 1,
                    nearest / std::max(0.001f, m_VRScale));
            }
        }

        if (!m_BodyGripInventoryEnabled && reloadDataValid && reloadJustPressed)
        {
            if (triggerInventoryFromOrigin(reloadActionData.activeOrigin))
            {
                reloadButtonDown = false;
                reloadJustPressed = false;
                m_BlockReloadUntilRelease = true;
            }
        }

        if (!m_BodyGripInventoryEnabled && crouchDataValid && crouchJustPressed)
        {
            if (triggerInventoryFromOrigin(crouchActionData.activeOrigin))
            {
                crouchButtonDown = false;
                crouchJustPressed = false;
                m_BlockCrouchUntilRelease = true;
            }
        }
    }

    auto suppressIfNeeded = [&](const vr::InputDigitalActionData_t& data,
        vr::ETrackedControllerRole role,
        bool suppressEnabled,
        bool& down,
        bool& justPressed) -> bool
        {
            if (!suppressEnabled)
                return false;
            if (!data.bActive)
                return false;
            if (!down && !justPressed)
                return false;

            if (originMatchesRole(data.activeOrigin, role))
            {
                down = false;
                justPressed = false;
                return true;
            }
            return false;
        };

    suppressIfNeeded(jumpActionData, gameplayLeftRole, m_SuppressActionsUntilGripReleaseLeft, jumpButtonDown, jumpJustPressed);
    suppressIfNeeded(jumpActionData, gameplayRightRole, m_SuppressActionsUntilGripReleaseRight, jumpButtonDown, jumpJustPressed);

    suppressIfNeeded(useActionData, gameplayLeftRole, m_SuppressActionsUntilGripReleaseLeft, useButtonDown, useJustPressed);
    suppressIfNeeded(useActionData, gameplayRightRole, m_SuppressActionsUntilGripReleaseRight, useButtonDown, useJustPressed);

    if (reloadDataValid)
    {
        suppressReload |= suppressIfNeeded(reloadActionData, gameplayLeftRole, m_SuppressActionsUntilGripReleaseLeft, reloadButtonDown, reloadJustPressed);
        suppressReload |= suppressIfNeeded(reloadActionData, gameplayRightRole, m_SuppressActionsUntilGripReleaseRight, reloadButtonDown, reloadJustPressed);
    }

    if (crouchDataValid)
    {
        suppressCrouch |= suppressIfNeeded(crouchActionData, gameplayLeftRole, m_SuppressActionsUntilGripReleaseLeft, crouchButtonDown, crouchJustPressed);
        suppressCrouch |= suppressIfNeeded(crouchActionData, gameplayRightRole, m_SuppressActionsUntilGripReleaseRight, crouchButtonDown, crouchJustPressed);
    }

    if (flashlightDataValid)
    {
        suppressIfNeeded(flashlightActionData, gameplayLeftRole, m_SuppressActionsUntilGripReleaseLeft, flashlightButtonDown, flashlightJustPressed);
        suppressIfNeeded(flashlightActionData, gameplayRightRole, m_SuppressActionsUntilGripReleaseRight, flashlightButtonDown, flashlightJustPressed);
    }

    if (resetDataValid)
    {
        suppressIfNeeded(resetActionData, gameplayLeftRole, m_SuppressActionsUntilGripReleaseLeft, resetButtonDown, resetJustPressed);
        suppressIfNeeded(resetActionData, gameplayRightRole, m_SuppressActionsUntilGripReleaseRight, resetButtonDown, resetJustPressed);
    }

    // Spectator/idle: map VR buttons to Source observer controls.
    // SecondaryAttack -> spec_next, PrimaryAttack -> spec_prev, Jump -> spec_mode.
    if (isObserverOrIdle && m_Game->m_EngineClient->IsInGame())
    {
        if (secondaryAttackJustPressed)
            m_Game->ClientCmd_Unrestricted("spec_prev");
        if (primaryAttackJustPressed)
            m_Game->ClientCmd_Unrestricted("spec_next");
        if (jumpJustPressed)
            m_Game->ClientCmd_Unrestricted("spec_mode");
    }

    if (nonVrServerMovementToggleJustPressed)
    {
        m_NonVRServerMovementAngleOverride = !m_NonVRServerMovementAngleOverride;
    }

    if (scopeToggleJustPressed)
    {
        ToggleScope();
    }

    const bool magazineInteractionBlocksFire = nativeDualReloadPulse || IsMagazineInteractionBlockingFire();
    const bool usingMountedWeaponForPrimary = vrAwareServerSupportPath && localPlayer && IsUsingMountedGun(localPlayer);
    // (The right trigger of the free hand in a dual reload works the magazines and slides: no click.)
    if (!usingMountedWeaponForPrimary &&
        (magazineInteractionBlocksFire || suppressMagazineEmptyClipAutoReload) &&
        primaryAttackJustPressed && !(DualReloadActive() && m_DualReload.FreeHand() == 0))
    {
        PlayMagazineInteractionBlockedFireEmptySound();
    }
    if (!usingMountedWeaponForPrimary &&
        (magazineInteractionBlocksFire || suppressMagazineEmptyClipAutoReload))
    {
        primaryAttackDown = false;
        primaryAttackJustPressed = false;
    }
    m_PrimaryAttackDown = primaryAttackDown;
    const bool dualPrimaryCommandDown = primaryAttackDown ||
        (dualLeftTriggerDown && !magazineInteractionBlocksFire && !suppressMagazineEmptyClipAutoReload);

    // Drive +attack only from the VR action state. IMPORTANT: do NOT spam "-attack" every frame,
    // otherwise real mouse1 cannot work in MouseMode (mouse1 triggers +attack, but we instantly cancel it).
    if (isObserverOrIdle)
    {
        // Don't hold +attack while spectating.
        if (m_PrimaryAttackCmdOwned)
        {
            m_Game->ClientCmd_Unrestricted("-attack");
            m_PrimaryAttackCmdOwned = false;
        }
    }
    else
    {
        if (dualPrimaryCommandDown && !m_PrimaryAttackCmdOwned)
        {
            m_Game->ClientCmd_Unrestricted("+attack");
            m_PrimaryAttackCmdOwned = true;
        }
        else if (!dualPrimaryCommandDown && m_PrimaryAttackCmdOwned)
        {
            m_Game->ClientCmd_Unrestricted("-attack");
            m_PrimaryAttackCmdOwned = false;
        }
    }

    vr::InputDigitalActionData_t voicePrimaryData{};
    vr::InputDigitalActionData_t voiceSecondaryData{};
    bool voicePrimaryDown = false;
    bool voiceSecondaryDown = false;
    bool voicePrimaryJustPressed = false;
    bool voiceSecondaryJustPressed = false;
    bool voiceComboValid = getComboStates(m_VoiceRecordCombo, voicePrimaryData, voiceSecondaryData,
        voicePrimaryDown, voiceSecondaryDown, voicePrimaryJustPressed, voiceSecondaryJustPressed);
    // The VoicePushToTalk button (OpenXR binding) talks like the combo: the
    // game's voice (+voicerecord, for players without the mod) and Opus voice.
    vr::InputDigitalActionData_t voicePttData{};
    bool voicePttDown = false;
    bool voicePttJustPressed = false;
    const bool voicePttValid = getActionState(&m_ActionVoicePushToTalk, voicePttData, voicePttDown, voicePttJustPressed);
    m_VoicePushToTalkDown = voicePttValid && voicePttDown;
    const bool voiceComboActive = (voiceComboValid && voicePrimaryDown && voiceSecondaryDown) || m_VoicePushToTalkDown;
    // 2.0.12: the combo and the button force the Opus gate open directly, so
    // in the game's open mic they need no +voicerecord (see UpdateVoiceRecordCommandState).
    OpusVoiceClient::SetControllerPushToTalk(voiceComboActive);
    const bool voiceComboJustActivated = (voiceComboValid && ((voicePrimaryJustPressed && voiceSecondaryDown) || (voiceSecondaryJustPressed && voicePrimaryDown))) ||
        (voicePttValid && voicePttJustPressed && voicePttDown);
    vr::InputDigitalActionData_t speechToTextActionData{};
    bool speechToTextDown = false;
    bool speechToTextJustPressed = false;
    const bool speechToTextValid = getActionState(&m_ActionSpeechToText, speechToTextActionData, speechToTextDown, speechToTextJustPressed);

    vr::InputDigitalActionData_t quickTurnPrimaryData{};
    vr::InputDigitalActionData_t quickTurnSecondaryData{};
    bool quickTurnPrimaryDown = false;
    bool quickTurnSecondaryDown = false;
    [[maybe_unused]] bool quickTurnPrimaryJustPressed = false;
    [[maybe_unused]] bool quickTurnSecondaryJustPressed = false;
    bool quickTurnComboValid = getComboStates(m_QuickTurnCombo, quickTurnPrimaryData, quickTurnSecondaryData,
        quickTurnPrimaryDown, quickTurnSecondaryDown, quickTurnPrimaryJustPressed, quickTurnSecondaryJustPressed);
    bool quickTurnComboPressed =
        !suppressSecondaryAttack &&
        quickTurnComboValid &&
        quickTurnPrimaryDown &&
        quickTurnSecondaryDown;
    vr::InputDigitalActionData_t viewmodelPrimaryData{};
    vr::InputDigitalActionData_t viewmodelSecondaryData{};
    bool viewmodelPrimaryDown = false;
    bool viewmodelSecondaryDown = false;
    [[maybe_unused]] bool viewmodelPrimaryJustPressed = false;
    [[maybe_unused]] bool viewmodelSecondaryJustPressed = false;
    bool viewmodelComboValid = getComboStates(m_ViewmodelAdjustCombo, viewmodelPrimaryData, viewmodelSecondaryData,
        viewmodelPrimaryDown, viewmodelSecondaryDown, viewmodelPrimaryJustPressed, viewmodelSecondaryJustPressed);
    const bool scopeAdjustActive = !suppressSecondaryAttack &&
        m_ViewmodelAdjustEnabled && !IsPhysicalScopeMode() && IsScopeActive() && m_ScopeWeaponIsFirearm &&
        viewmodelComboValid && viewmodelPrimaryDown && viewmodelSecondaryDown;
    const bool adjustViewmodelActive = !suppressSecondaryAttack &&
        !scopeAdjustActive && m_ViewmodelAdjustEnabled &&
        viewmodelComboValid && viewmodelPrimaryDown && viewmodelSecondaryDown;

    if (scopeAdjustActive && !m_AdjustingScope)
    {
        if (m_AdjustingViewmodel)
        {
            m_AdjustingViewmodel = false;
            m_AdjustingKey.clear();
            m_AdjustSuppressControllerUntil = {};
            m_AdjustControllerSuppressed = false;
            if (m_ViewmodelAdjustmentsDirty)
                SaveViewmodelAdjustments();
        }

        m_AdjustingScope = true;
        m_AdjustStartScopeLeftPos = m_LeftControllerPosAbs;
        m_AdjustStartScopeOverlayOffset = { m_ScopeOverlayXOffset, m_ScopeOverlayYOffset, m_ScopeOverlayZOffset };
        m_AdjustingScopeKey = m_CurrentScopeAdjustmentKey;
    }
    else if (!scopeAdjustActive && m_AdjustingScope)
    {
        m_AdjustingScope = false;
        m_AdjustingScopeKey.clear();
        if (m_ScopeAdjustmentsDirty)
            SaveScopeAdjustments();
    }

    if (adjustViewmodelActive && !m_AdjustingViewmodel)
    {
        m_AdjustingViewmodel = true;
        m_AdjustStartLeftPos = m_LeftControllerPosAbs;
        m_AdjustStartLeftAng = m_LeftControllerAngAbs;
        m_AdjustStartViewmodelPos = m_ViewmodelPosAdjust;
        m_AdjustStartViewmodelAng = m_ViewmodelAngAdjust;
        m_AdjustStickViewmodelAng = { 0.0f, 0.0f, 0.0f };
        m_AdjustStartViewmodelForward = m_ViewmodelForward;
        m_AdjustStartViewmodelRight = m_ViewmodelRight;
        m_AdjustStartViewmodelUp = m_ViewmodelUp;
        m_AdjustSuppressControllerUntil = {};
        m_AdjustControllerSuppressed = false;
        m_AdjustingKey = m_CurrentViewmodelKey;
    }
    else if (!adjustViewmodelActive && m_AdjustingViewmodel)
    {
        m_AdjustingViewmodel = false;
        m_AdjustingKey.clear();
        m_AdjustSuppressControllerUntil = {};
        m_AdjustControllerSuppressed = false;
        if (m_ViewmodelAdjustmentsDirty)
        {
            SaveViewmodelAdjustments();
        }

    }

    if (resetJustPressed)
    {
        if (crouchButtonDown)
        {
            SendFunctionKey(VK_F2);
        }
        else
        {
            m_CrouchToggleActive = !m_CrouchToggleActive;
            ResetPosition();
        }
    }

    if (!m_VoiceRecordActive && voiceComboJustActivated)
    {
        m_VoiceRecordActive = true;
        UpdateVoiceRecordCommandState();
    }

    if (m_VoiceRecordActive && !voiceComboActive)
    {
        m_VoiceRecordActive = false;
        UpdateVoiceRecordCommandState();
    }

    if (!m_SpeechToTextEnabled && m_SpeechToTextCaptureActive)
    {
        EndSpeechToTextCapture(false);
    }

    if (m_SpeechToTextEnabled && !m_SpeechToTextCaptureActive && speechToTextValid && speechToTextJustPressed)
    {
        BeginSpeechToTextCapture();
    }

    if (m_SpeechToTextCaptureActive && (!speechToTextValid || !speechToTextDown))
    {
        EndSpeechToTextCapture(true);
    }

    reloadButtonDown = (((reloadButtonDown || gestureReloadActive) && !suppressReload) || magazineInteractionReloadPulse);
    secondaryAttackActive =
        (secondaryAttackActive || gestureSecondaryAttackActive) &&
        !suppressSecondaryAttack;

    const bool manualReloadOwnsInput = !nativeDualReload &&
        m_PhysicalReloadOwnsStockInput.load(std::memory_order_acquire);
    const bool explicitBackendReload = nativeDualReloadPulse || nativeAmmoReloadPulse || magazineInteractionReloadPulse;
    const bool wantReload = l4d2vr_magazine::WantsNativeReload(
        !crouchButtonDown && reloadButtonDown && !adjustViewmodelActive && !scopeAdjustActive,
        manualReloadOwnsInput, explicitBackendReload);
    if (wantReload && !m_ReloadCmdOwned &&
        (nativeDualReload || nativeAmmoReloadPulse || !m_MagazineInteractionUseButtonDisbleReloadCommand || !m_MagazineInteractionUseButtonGripInput || !m_MagazineInteractionEnabled || !magazineGripDown))
    {
        m_Game->ClientCmd_Unrestricted("+reload");
        m_ReloadCmdOwned = true;
        if (magazineInteractionReloadPulse)
            MarkMagazineInteractionReloadCommandIssued();
    }
    else if (wantReload && magazineInteractionReloadPulse && m_ReloadCmdOwned)
    {
        MarkMagazineInteractionReloadCommandIssued();
    }
    else if (m_ReloadCmdOwned &&
        (!wantReload || (!nativeDualReload && !nativeAmmoReloadPulse && m_MagazineInteractionUseButtonDisbleReloadCommand && m_MagazineInteractionUseButtonGripInput && m_MagazineInteractionEnabled && magazineGripDown)))
    {
        m_Game->ClientCmd_Unrestricted("-reload");
        m_ReloadCmdOwned = false;
    }

    {
        const bool wantAttack2 = secondaryAttackActive && !adjustViewmodelActive && !scopeAdjustActive;
        if (isObserverOrIdle)
        {
            // Don't hold +attack2 while spectating.
            if (m_SecondaryAttackCmdOwned)
            {
                m_Game->ClientCmd_Unrestricted("-attack2");
                m_SecondaryAttackCmdOwned = false;
            }
        }
        else
        {
            if (wantAttack2 && !m_SecondaryAttackCmdOwned)
            {
                if (freeHandTriggerOwnedByGun && offHandTriggerDown && !gestureSecondaryAttackActive)
                    m_FreeHandTriggerLeakSerial.fetch_add(1u, std::memory_order_acq_rel);
                m_Game->ClientCmd_Unrestricted("+attack2");
                m_SecondaryAttackCmdOwned = true;
                TriggerShoveHaptics(true);
                TriggerShoveHaptics(false);
            }
            else if (!wantAttack2 && m_SecondaryAttackCmdOwned)
            {
                m_Game->ClientCmd_Unrestricted("-attack2");
                m_SecondaryAttackCmdOwned = false;
            }
        }
    }

    if (quickTurnComboPressed && !m_QuickTurnTriggered)
    {
        m_RotationOffset += 180.0f;
        m_RotationOffset -= 360 * std::floor(m_RotationOffset / 360);
        m_QuickTurnTriggered = true;
    }
    else if (!quickTurnComboPressed)
    {
        m_QuickTurnTriggered = false;
    }

    if (!m_BodyGripInventoryEnabled && (secondaryAttackActive || !m_RequireSecondaryAttackForItemSwitch))
    {
        if (PressedDigitalAction(m_ActionPrevItem, true))
        {
            m_Game->ClientCmd_Unrestricted("invprev");
        }
        else if (PressedDigitalAction(m_ActionNextItem, true))
        {
            m_Game->ClientCmd_Unrestricted("invnext");
        }
    }

    const bool wantDuck = (!suppressCrouch) && (crouchButtonDown || m_CrouchToggleActive);
    // IMPORTANT: only release -duck if *we* previously issued +duck.
    // Otherwise we would cancel the player's real keyboard input (e.g. Ctrl +duck in mouse mode).
    if (wantDuck && !m_DuckCmdOwned)
    {
        m_Game->ClientCmd_Unrestricted("+duck");
        m_DuckCmdOwned = true;
    }
    else if (!wantDuck && m_DuckCmdOwned)
    {
        m_Game->ClientCmd_Unrestricted("-duck");
        m_DuckCmdOwned = false;
    }

    if (flashlightJustPressed)
    {
        // Crouch + flashlight votes yes (F1). The right stick's own crouch
        // (pulled back while it is clicked) is not that combo.
        if (crouchButtonDown && !m_StickCrouchDown)
            SendFunctionKey(VK_F1);
        else
            IssueFlashlightToggle(true);
    }

    if (PressedDigitalAction(m_Spray, true))
    {
        m_Game->ClientCmd_Unrestricted("impulse 201");
    }

    // Toggle: suppress primary fire when the aim line is currently hitting a teammate.
    // This is a pure client-side guard: we simply clear IN_ATTACK in CreateMove.
    if (PressedDigitalAction(m_ActionFriendlyFireBlockToggle, true))
    {
        m_BlockFireOnFriendlyAimEnabled = !m_BlockFireOnFriendlyAimEnabled;
    }

    auto isWalkPressCommand = [](const std::string& cmd) -> bool
        {
            // Match the first token only (allow "+walk;..." or "+walk ...").
            size_t start = cmd.find_first_not_of(" \t\r\n");
            if (start == std::string::npos)
                return false;
            size_t end = cmd.find_first_of(" \t\r\n;\"", start);
            std::string token = cmd.substr(start, (end == std::string::npos) ? std::string::npos : (end - start));
            std::transform(token.begin(), token.end(), token.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return token == "+walk";
        };

    auto extractCommandToken = [](const std::string& cmd) -> std::string
        {
            size_t start = cmd.find_first_not_of(" \t\r\n");
            if (start == std::string::npos)
                return {};
            size_t end = cmd.find_first_of(" \t\r\n;\"", start);
            std::string token = cmd.substr(start, (end == std::string::npos) ? std::string::npos : (end - start));
            std::transform(token.begin(), token.end(), token.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return token;
        };

    auto handleInternalCustomActionCommand = [&](const CustomActionBinding& binding, const vr::InputDigitalActionData_t& actionData) -> bool
        {
            const std::string token = extractCommandToken(binding.command);
            if (token.empty())
                return false;

            auto setThirdPersonFrontView = [&](bool enabled)
                {
                    if (m_ThirdPersonFrontViewEnabled == enabled)
                        return;
                    m_ThirdPersonFrontViewEnabled = enabled;
                };
            auto triggerQuickTurnOnce = [&]()
                {
                    m_RotationOffset += 180.0f;
                    m_RotationOffset -= 360.0f * std::floor(m_RotationOffset / 360.0f);
                };

            // Teleport now has its own SteamVR action. Swallow legacy CustomAction
            // tokens so old config files do not send an unknown console command.
            if (token == "teleport" || token == "vr_teleport" || token == "vr_teleportlocomotion")
                return true;

            if (token == "thirdpersonfronttoggle" || token == "vr_thirdpersonfronttoggle" || token == "vr_toggle_thirdpersonfront")
            {
                if (actionData.bState && actionData.bChanged)
                {
                    setThirdPersonFrontView(!m_ThirdPersonFrontViewEnabled);
                    triggerQuickTurnOnce();
                }
                return true;
            }

            if (token == "thirdpersonfronton" || token == "vr_thirdpersonfront_on")
            {
                if (actionData.bState && actionData.bChanged)
                    setThirdPersonFrontView(true);
                return true;
            }

            if (token == "thirdpersonfrontoff" || token == "vr_thirdpersonfront_off")
            {
                if (actionData.bState && actionData.bChanged)
                    setThirdPersonFrontView(false);
                return true;
            }

            return false;
        };

    auto handleCustomAction = [&](size_t index, vr::VRActionHandle_t& actionHandle, const CustomActionBinding& binding)
        {
            vr::InputDigitalActionData_t actionData{};
            const bool available = GetDigitalActionData(actionHandle, actionData) && actionData.bActive;
            if (!available)
            {
                m_CustomActionInputs.Reconcile(index, {}, false);
                return;
            }

            // If a CustomAction is mapped to +walk (press/release), optionally use it as a
            // hint to force third-person *rendering* while held. This is useful for slide
            // mods that switch the gameplay camera to third-person when +walk is active.
            if (m_ThirdPersonRenderOnCustomWalk && binding.usePressReleaseCommands && isWalkPressCommand(binding.command))
            {
                m_CustomWalkHeld = m_CustomWalkHeld || actionData.bState;
            }

            if (handleInternalCustomActionCommand(binding, actionData))
            {
                m_CustomActionInputs.Reconcile(index, {}, false);
                return;
            }

            l4d2vr_input::HeldTarget target{};
            if (binding.virtualKey.has_value() && binding.holdVirtualKey)
            {
                target.kind = l4d2vr_input::HeldTarget::Kind::VirtualKey;
                target.virtualKey = *binding.virtualKey;
            }
            else if (!binding.virtualKey.has_value() && binding.usePressReleaseCommands)
            {
                target.kind = l4d2vr_input::HeldTarget::Kind::Command;
                target.pressCommand = binding.command;
                target.releaseCommand = binding.releaseCommand;
            }
            // Own the original release target and reconcile the current state.
            // A release edge can be missed while menus or tracking interrupt input.
            m_CustomActionInputs.Reconcile(index, target, actionData.bState);
            if (binding.virtualKey.has_value())
            {
                if (!binding.holdVirtualKey && actionData.bState && actionData.bChanged)
                {
                    SendVirtualKey(*binding.virtualKey);
                }
                return;
            }
            if (binding.usePressReleaseCommands)
                return;
            if (actionData.bState && actionData.bChanged && !binding.command.empty())
                m_Game->ClientCmd_Unrestricted(binding.command.c_str());
        };

    handleCustomAction(0u, m_CustomAction1, m_CustomAction1Binding);
    handleCustomAction(1u, m_CustomAction2, m_CustomAction2Binding);
    handleCustomAction(2u, m_CustomAction3, m_CustomAction3Binding);
    handleCustomAction(3u, m_CustomAction4, m_CustomAction4Binding);
    handleCustomAction(4u, m_CustomAction5, m_CustomAction5Binding);
    m_CustomActionInputs.Flush([&](const l4d2vr_input::HeldTarget& target, bool down)
        { SendCustomActionTransition(target, down); });
    UpdateTeleportTargeting();

    auto showTopHud = [&]()
        {
            l4d2vr_backend::Overlay()->ShowOverlay(m_HUDTopHandle);
        };

    auto hideTopHud = [&]()
        {
            l4d2vr_backend::Overlay()->HideOverlay(m_HUDTopHandle);
        };

    auto hideBottomHud = [&]()
        {
            for (vr::VROverlayHandle_t& overlay : m_HUDBottomHandles)
                l4d2vr_backend::Overlay()->HideOverlay(overlay);
        };

    const bool menuActive = m_Game->m_EngineClient->IsPaused();
    const bool cursorVisible = m_Game->m_VguiSurface && m_Game->m_VguiSurface->IsCursorVisible();
    UpdateHudLiftGestureState(true);
    const bool wantsTopHud = menuActive || cursorVisible || IsGameplayHudRequested();
    const int queueModeNow = (m_Game != nullptr) ? m_Game->GetMatQueueMode() : 0;
    const bool queuedHudGate = (queueModeNow != 0);
    const bool renderedHudNow = m_RenderedHud.load(std::memory_order_acquire);
    if (queuedHudGate && renderedHudNow)
        MarkQueuedHudFresh();

    const bool hudReadyForDisplay = renderedHudNow || (queuedHudGate && IsQueuedHudFresh());
    if ((wantsTopHud && hudReadyForDisplay) || menuActive)
    {
        RepositionOverlays();
        showTopHud();
    }
    else
    {
        hideTopHud();
    }

    m_Game->ClientCmd_Unrestricted("-showscores");

    hideBottomHud();
    m_RenderedHud.store(false, std::memory_order_release);

    if (PressedDigitalAction(m_Pause, true))
    {
        m_Game->ClientCmd_Unrestricted("gameui_activate");
        RepositionOverlays();
        showTopHud();
        hideBottomHud();
    }
}

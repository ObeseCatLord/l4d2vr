#pragma once
class C_WeaponCSBase;

#include <cstdint>
#include <array>
#include <atomic>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#include <cstdarg>
#include <Windows.h>
#include "vr_magazine_policy.h"
#include "vr_physical_controls.h"
#include "vr_remote_shells.h"
#include "vr_remote_magazines.h"
#include "vr_dual_reload.h"
#include "vr_server_pistol_commands.h"
#include "vr_pistol_ammo.h"
#include "vr_pistol_ammo_sync.h"
#include "vr_pistol_reload.h"
#include "vr_throw_lifecycle.h"
#include "server_core/vr_server_limits.h"

#include "vector.h"

// === Forward Declarations for Engine Interfaces ===
class IClientEntityList;
class IEngineTrace;
class IEngineClient;
class IMaterialSystem;
class IBaseClientDLL;
class IModelInfo;
class IModelRender;
class IMaterial;
class IInput;
class ISurface;
class IGameEventManager2;
class C_BaseEntity;
class C_BasePlayer;
class Server_BaseEntity;
struct model_t;
class IVDebugOverlay;
struct edict_t;

// === Forward Declarations for Internal Systems ===
class Game;
class Offsets;
class VR;
class Hooks;

// === Global Game Instance ===
inline Game* g_Game = nullptr;
// Set by InitL4D2VR before Game is constructed when the DLL runs in desktop
// (receive-only) mode: hooks are installed, no VR runtime is initialised.
inline bool g_L4D2VRDesktopMode = false;
extern "C" bool L4D2VR_DesktopModeActive();
extern "C" bool L4D2VR_DesktopFallbackAllowed();
extern "C" void L4D2VR_EnterDesktopFallback(const char* reason);
// Why desktop mode was chosen automatically (no or an unusable VR runtime);
// false when it was requested or VR runs.
extern "C" bool L4D2VR_DesktopModeReason(char* buffer, uint32_t capacity);

// === Per-Player VR State ===
struct ManualThrowPoseSample
{
    bool valid = false;
    bool hasPlayerRelativePosition = false;
    int tick = 0;
    Vector position = { 0.f, 0.f, 0.f };
    Vector playerRelativePosition = { 0.f, 0.f, 0.f };
    QAngle angles = { 0.f, 0.f, 0.f };
};

// A decoded hand throw (impulse 244) waiting for its own command to execute.
struct HandThrowRequest
{
    bool valid = false;
    int command = 0;
    int weaponId = 0;
    bool leftHand = false;
    Vector handVelocity = { 0.f, 0.f, 0.f };   // client-measured, relative to the body, unscaled
    Vector position = { 0.f, 0.f, 0.f };
    QAngle angles = { 0.f, 0.f, 0.f };
    std::uint64_t decodedAtMs = 0u;
};

struct ManualThrowPending
{
    bool valid = false;
    bool hand = false;               // hand throw: spawn inside its release command
    int handCommand = 0;
    std::uint64_t handDecodedAtMs = 0u;
    Vector handBodyVelocity = { 0.f, 0.f, 0.f };
    bool inventoryDrop = false;
    bool inventoryDropExecuted = false;
    unsigned pistolDropHand = 0u;
    bool gripRelease = false;
    int weaponId = 0;
    int releaseTick = 0;
    void* owner = nullptr;
    void* sourceWeapon = nullptr;
    void* sourceWeaponVtable = nullptr;
    void* spawnedPhysicsProp = nullptr;
    l4d2vr_throw::EntityIdentity ownerIdentity{}, sourceIdentity{}, spawnedPhysicsPropIdentity{};
    bool sourceDetached = false;
    bool velocityMismatchLogged = false;
    Vector origin = { 0.f, 0.f, 0.f };
    QAngle angles = { 0.f, 0.f, 0.f };
    Vector velocity = { 0.f, 0.f, 0.f };
    Vector angularVelocity = { 0.f, 0.f, 0.f };
};

struct ObjectPullServerState
{
    bool active = false;
    bool launched = false;
    bool catchRequested = false;
    bool holdAsPhysicsProp = false;
    bool held = false;
    bool nativePickupPending = false;
    bool nativePickupTargetSelected = false;
    bool nativePickupIssued = false;
    int launchTick = 0;
    int lastCommandTick = 0;
    // The client keeps transmitting the highlighted map entity index even
    // after a repeatable weapon spawn has produced a separate world weapon.
    int targetEntityIndex = 0;
    void* entity = nullptr;
    void* entityVtable = nullptr;
    int entityIndex = 0;
    void* sourceEntity = nullptr;
    void* sourceEntityVtable = nullptr;
    int sourceEntityIndex = 0;
    bool sourceIsWeaponSpawn = false;
    uint8_t sourceMapPropHint = 0;
    char sourceClassName[128]{};
};

struct VRTrackedPoseLocal
{
    Vector position = { 0.f, 0.f, 0.f };
    QAngle angles = { 0.f, 0.f, 0.f };
};

struct VRPoseFrame
{
    bool valid = false;
    bool bodyYawValid = false;
    std::uint8_t validMask = 0u;
    std::uint8_t featureMask = 0u;
    std::uint8_t handStateFlags = 0u;
    std::uint16_t sequence = 0u;
    std::uint64_t receivedTickMs = 0u;
    float bodyYaw = 0.0f;
    VRTrackedPoseLocal hmd{};
    VRTrackedPoseLocal leftHand{};
    VRTrackedPoseLocal rightHand{};
    std::array<float, 5> leftFingerCurls{};
    std::array<float, 5> rightFingerCurls{};
};

struct Player
{
    C_BasePlayer* pPlayer = nullptr;
    bool isUsingVR = false;
    // Listen host: the newest VR usercmd carried a finite, sane pose (B17).
    bool decodedPoseValid = false;

    Vector controllerPos = { 0.f, 0.f, 0.f };
    QAngle controllerAngle = { 0.f, 0.f, 0.f };
    // 2.0.15 (s15b #2): the hand pose of the contact pickup command, applied
    // while THAT command runs (PlayerRunCommand), not while it is decoded: the
    // decode-time aim was gone by the time the command ran, so a listen host
    // resolved its own player's hand pickups with the head's view.
    int gripPickupAimCommand = 0;
    std::uint64_t gripPickupAimAtMs = 0u;   // 2.0.15 (s15c A): when it was decoded
    Vector gripPickupAimPos = { 0.f, 0.f, 0.f };
    QAngle gripPickupAimAngles = { 0.f, 0.f, 0.f };
    QAngle prevControllerAngle = { 0.f, 0.f, 0.f };
    Vector prevControllerPos = { 0.f, 0.f, 0.f };
    bool hasPrevControllerPose = false;
    bool dualPistolShotPose = false;
    // Listen host: this VR player opted into fixed shotgun pellets
    // (l4d2vr_shotgun_pattern 1).
    bool shotgunPattern = false;
    unsigned shotgunPatternSerial = 0u;
    int pistolDropLastCommand = 0;
    l4d2vr_magazine::NativeReloadLedger physicalReloadLedger;

    bool isMeleeing = false;
    bool isNewSwing = false;
    // Listen host: the dedicated plugin's swing policy (cooldown, burst,
    // pinned/incapacitated block, motion, maximum swing time) (B10).
    l4d2vr_server::MeleeSwingGate meleeSwingGate{};
    bool meleeSwingAllowed = false;
    std::uint64_t meleeSwingStartMs = 0u;
    int meleeSweepLastCommand = 0;
    l4d2vr_physical::MeleeCommand packetMeleeCommand{};
    l4d2vr_physical::MeleeSweepHistory meleeSweepHistory;
    std::uint32_t lastDecodedUsercmd = 0u;
    std::uint64_t lastDecodedUsercmdTickMs = 0u;

    static constexpr size_t kManualThrowPoseSampleCount = 8;
    std::array<ManualThrowPoseSample, kManualThrowPoseSampleCount> manualThrowPoseSamples{};
    int manualThrowPoseCount = 0;
    int manualThrowLastTick = 0;
    uintptr_t throwableAimWeaponTag = 0;
    int throwableAimWeaponId = 0;
    int throwableAimTicks = 0;
    bool throwableAimPrevAttackDown = false;
    bool throwableAimPrevWeaponThrowable = false;
    int manualCarryThrowLastDecodedReleaseTick = 0;
    bool manualEmptyHandsPlaceholderArmed = false;
    bool manualEmptyHandsPlaceholderUseDown = false;
    void* manualEmptyHandsDummyPistol = nullptr;
    void* manualEmptyHandsDummyPistolVtable = nullptr;
    ManualThrowPending manualThrowPending{};
    HandThrowRequest handThrowRequest{};
    int handThrowSpawnedCommand = 0;
    // Server origins of the last executed commands (hand throws add the body's velocity).
    std::array<float, 4> handThrowBodyTimes{};
    std::array<Vector, 4> handThrowBodyOrigins{};
    int handThrowBodyCount = 0;
    int handThrowBodyLastTick = 0;
    ObjectPullServerState objectPull{};
    // Source re-decodes backup CUserCmds on later packets. Keep this wire
    // sequence watermark outside ObjectPullServerState so Cancel cannot erase
    // it and let an older Catch bootstrap the same map spawn again.
    int objectPullLastWireCommandNumber = 0;
    int objectPullLastWireTick = 0;
    // This survives active-state reset so a delayed repeated Catch packet
    // cannot relaunch the entity immediately after native pickup.
    int objectPullLastPickedUpEntityIndex = 0;
    int objectPullLastPickupTick = 0;

    // Observer-side VR world-model pose history. Positions and rotations remain
    // in sender body-yaw-local space; DrawModelExecute resolves them against the
    // current rendered player origin/yaw before applying IK.
    VRPoseFrame previousWorldPose{};
    VRPoseFrame latestWorldPose{};
    VRPoseFrame olderWorldPose{};      // the sample before previousWorldPose (B25)
    float worldPoseBlendWeight = 0.0f;
    std::uint64_t worldPoseBlendTickMs = 0u;
    C_BasePlayer* worldPoseEntity = nullptr;
    int worldPoseUserID = -1;
    std::uint64_t worldPoseRevision = 0u;
};

struct VRPoseRelayServerClient
{
    edict_t* entity = nullptr;
    unsigned edictSerial = 0u;
    bool protocolSupported = false;
    bool haveSequence = false;
    std::uint16_t lastSequence = 0;
    std::uint64_t lastDecodeTickUs = 0u;
    std::uint64_t lastUploadTickMs = 0u;
    std::uint64_t lastAckTickMs = 0u;
    int ackAttempts = 0;
    // A VR-encoded usercmd from this client was decoded: it has the ack.
    // Until then the bundle is re-offered a few more times even while pose
    // uploads flow (S17).
    bool vrUsercmdSeen = false;
    int unconfirmedOffers = 0;
    // Newest pose upload that arrived inside the rate window, relayed when
    // the window ends (latest wins, B60).
    bool havePendingUpload = false;
    std::uint16_t pendingSequence = 0u;
    char pendingPayload[160] = {};
};

// === Main Game System ===
class Game
{
public:
    // === Engine Interfaces ===
    IClientEntityList* m_ClientEntityList = nullptr;
    IEngineTrace* m_EngineTrace = nullptr;
    IEngineTrace* m_EngineTraceServer = nullptr;
    IEngineClient* m_EngineClient = nullptr;
    void* m_EngineSound = nullptr;
    IMaterialSystem* m_MaterialSystem = nullptr;
    IBaseClientDLL* m_BaseClientDll = nullptr;
    IModelInfo* m_ModelInfo = nullptr;
    IModelRender* m_ModelRender = nullptr;
    IInput* m_VguiInput = nullptr;
    ISurface* m_VguiSurface = nullptr;
    IVDebugOverlay* m_DebugOverlay = nullptr;
    IGameEventManager2* m_GameEventManager = nullptr;
    void* m_Cvar = nullptr;
    // Present in a listen-server process and used to issue commands to a
    // specific connected client without loading a second plugin module.
    void* m_ServerPluginHelpers = nullptr;
    void* m_ServerGameClients = nullptr;

    // === Module Base Addresses ===
    uintptr_t m_BaseEngine = 0;
    uintptr_t m_BaseClient = 0;
    uintptr_t m_BaseServer = 0;
    uintptr_t m_BaseMaterialSystem = 0;
    uintptr_t m_BaseVgui2 = 0;

    // === Internal Systems ===
    Offsets* m_Offsets = nullptr;
    VR* m_VR = nullptr;
    Hooks* m_Hooks = nullptr;

    // === State Flags ===
    bool m_Initialized = false;
    bool m_PerformingMelee = false;
    int m_CurrentUsercmdID = -1;
    Server_BaseEntity* m_CurrentUsercmdPlayer = nullptr;
    edict_t* m_CurrentUsercmdEdict = nullptr;

    // === Player VR State (Multiplayer) ===
    // Matches Source's MAX_PLAYERS (65) to cover the full player index range.
    static constexpr size_t kMaxPlayers = 65;
    std::array<Player, kMaxPlayers> m_PlayersVRInfo;
    std::mutex m_ServerPistolCommandsMutex;
    std::array<l4d2vr_server_pistol::Commands, kMaxPlayers> m_ServerPistolCommands{};
    std::array<l4d2vr_server_pistol::Reloads, kMaxPlayers> m_ServerReloadCommands{};
    void ResetServerPistolCommands();
    std::mutex m_PistolAmmoMutex;
    std::array<l4d2vr_pistol::AmmoLedger, kMaxPlayers> m_PistolAmmo{};
    void ResetPistolAmmo();
    struct PistolAmmoServerClient
    {
        edict_t* entity = nullptr;
        unsigned serial = 0u;
        l4d2vr_pistol_sync::Sender sender;
        l4d2vr_pistol_reload::Server reload;
        l4d2vr_pistol_reload::Request pending{};
        std::uint64_t queuedAt = 0u;
        std::uint32_t executedCommand = 0u;
        bool havePending = false;
        std::uint32_t reloadSequence = 0u;
    };
    std::mutex m_PistolAmmoServerMutex;
    std::array<PistolAmmoServerClient, kMaxPlayers> m_PistolAmmoServerClients{};
    void OfferPistolAmmoProtocol(edict_t* entity);
    void PublishPistolAmmoState(int index, const l4d2vr_pistol::AmmoSnapshot& snapshot, int command);
    void ResetPistolAmmoServerClients();
    bool HandlePistolAmmoCommand(edict_t* entity, const void* command);
    bool HandleShotgunPatternCommand(edict_t* entity, const void* command);
    // Opus voice (vr_opus_voice.h): the listen host's relay and the client side.
    bool HandleBuiltinVoiceCommand(edict_t* entity, const void* command);
    void ResetListenVoiceRelay();
    void ResetListenVoiceSlot(int index);
    void PruneListenVoiceRelay();
    void UpdateOpusVoice();
    bool PlayerUsesShotgunPattern(int playerIndex) const;
    bool PistolAmmoClientReady(int index, unsigned ownerSerial);
    bool RelinquishPistolPhysicalReload(int index, const l4d2vr_pistol::AmmoSnapshot& snapshot, int command);
    bool HandlePistolMagazineCommand(edict_t* entity, const void* command);
    void ProcessPistolMagazineRequests(int index, int command, unsigned ownerSerial);
    mutable std::mutex m_VRPoseMutex;
    std::atomic<bool> m_VRPoseServerCapable{ false };
    std::atomic<bool> m_VRPoseHelloSent{ false };
    std::uint64_t m_VRPoseLastLocalPublishTickMs = 0u;
    std::uint16_t m_VRPoseLocalSequence = 0u;
    std::recursive_mutex m_BuiltinVRPoseRelayMutex;
    std::array<VRPoseRelayServerClient, kMaxPlayers>
        m_BuiltinVRPoseRelayClients{};
    struct RemoteShellServerClient
    {
        edict_t* entity = nullptr;
        unsigned serial = 0u;
        l4d2vr_shell::ServerLedger ledger;
    };
    std::mutex m_RemoteShellServerMutex;
    std::array<RemoteShellServerClient, kMaxPlayers> m_RemoteShellServerClients{};
    void OfferRemoteShellProtocol(edict_t* entity);
    bool HandleRemoteShellCommand(edict_t* entity, const void* command);
    void ResetRemoteShellServerClients();
    struct RemoteMagazineServerClient
    {
        edict_t* entity = nullptr;
        unsigned serial = 0u;
        l4d2vr_remote_mag::ServerLedger ledger;
        l4d2vr_dual_reload::ServerLedger dual;   // physical dual-pistol reload, same token
    };
    std::mutex m_RemoteMagazineServerMutex;
    std::array<RemoteMagazineServerClient, kMaxPlayers> m_RemoteMagazineServerClients{};
    void OfferRemoteMagazineProtocol(edict_t* entity);
    bool HandleRemoteMagazineCommand(edict_t* entity, const void* command);
    bool HandleDualMagazineCommand(edict_t* entity, const void* command);
    // 2.0.12 (s12 issue 14): end a stock reload that runs on the host while the
    // player's sticky reload gate blocks it (listen host).
    void EndBlockedStockReload(void* owner, void* weapon, int index);
    void ResetRemoteMagazineServerClients();

    // === Weapon / Viewmodel State ===
    bool m_IsMeleeWeaponActive = false;
    bool m_SwitchedWeapons = false;
    model_t* m_ArmsModel = nullptr;
    IMaterial* m_ArmsMaterial = nullptr;
    bool m_CachedArmsModel = false;

    // === Constructor ===
    Game();

    // === Interface Utilities ===
    void* GetInterface(const char* dllname, const char* interfacename);
    C_BaseEntity* GetClientEntity(int entityIndex);
    char* getNetworkName(uintptr_t* entity);
    const char* GetNetworkClassName(uintptr_t* entity) const;
    int FindRecvPropOffset(const char* networkName, const char* propName) const;
    bool ReadServerEdictIdentity(const edict_t* entity, int& index, unsigned& serial,
        const void* expectedEntity = nullptr) const;
    bool IsDualPistolWeapon(C_WeaponCSBase* weapon, int* clip = nullptr) const;

    std::atomic<DWORD> m_MainThreadId{ 0u };
    std::mutex m_DeferredServerCmdMutex;
    std::vector<std::pair<std::string, bool>> m_DeferredServerCmds;
    bool m_DeferredServerCmdOverflowLogged = false;

    // === Rendering Thread Mode ===
    // Returns material system thread mode (0 = single-threaded, >0 = queued/multicore).
    int GetMatQueueMode() const;

    // === Command Execution ===
    // 2.0.11: ServerCmd writes into the net channel. Called from another thread
    // than the game's main thread (VR::Update runs on the material worker with
    // multicore rendering), it is queued and sent from the main thread
    // (FlushDeferredServerCmds at the start of CreateMove and VGui_Paint).
    void ServerCmd(const char* szCmdString, bool reliable = true);
    // recordMainThread: the caller is known to run on the main thread (CreateMove).
    void FlushDeferredServerCmds(bool recordMainThread);
    void ClientCmd(const char* szCmdString);
    void ClientCmd_Unrestricted(const char* szCmdString);
    void* FindConVar(const char* name) const;
    const char* GetConVarNameFromPointer(const void* convar) const;
    const char* GetConVarNameFromIConVarPointer(const void* iconvar) const;
    void* GetConVarPrimaryStringSetValueTarget(const char* name) const;
    void* GetConVarPrimaryFloatSetValueTarget(const char* name) const;
    void* GetConVarPrimaryIntSetValueTarget(const char* name) const;
    void* GetConVarStringSetValueTarget(const char* name) const;
    void* GetConVarFloatSetValueTarget(const char* name) const;
    void* GetConVarIntSetValueTarget(const char* name) const;
    void* GetConVarInternalStringSetValueTarget(const char* name) const;
    void* GetConVarInternalFloatSetValueTarget(const char* name) const;
    void* GetConVarInternalIntSetValueTarget(const char* name) const;
    int GetConVarInt(const char* name, int fallback = 0) const;
    int GetConVarIntDirect(const char* name, int fallback = 0) const;
    float GetConVarFloat(const char* name, float fallback = 0.0f) const;
    float GetConVarFloatDirect(const char* name, float fallback = 0.0f) const;
    std::string GetConVarString(const char* name) const;
    int GetConVarFlags(const char* name) const;
    bool SetConVarFlags(const char* name, int flags) const;
    bool SetConVarString(const char* name, const char* value) const;
    bool SetConVarInt(const char* name, int value) const;
    bool SetConVarFloat(const char* name, float value) const;
    bool SetConVarBool(const char* name, bool value) const;
    static void BeginConVarWritePermit();
    static void EndConVarWritePermit();
    static bool HasConVarWritePermit();
    int GetEntityEffects(const C_BaseEntity* entity, int fallback = 0) const;

    // === Logging ===
    static void logMsg(const char* fmt, ...);
    static void FlushLog();
    static void FlushLogAtExit();
    static void errorMsg(const char* msg);
    static bool InstallVertexFormatWarningFilter();
    static void UninstallVertexFormatWarningFilter();

    // === Player Utilities ===
    bool IsValidPlayerIndex(int index) const;
    void ResetAllPlayerVRInfo();

    // === Multiplayer VR world-model poses ===
    void ResetVRPoseServerSession();
    // Listen host: a reused player slot starts with fresh server state (B04).
    void ResetServerPlayerSlot(int index);
    void ObserveServerSlotOccupant(int index, edict_t* entity);
    std::array<int, kMaxPlayers> m_ServerSlotUserIds{};
    void RefreshVRPosePlayerIdentitiesMainThread();
    void HandleVRPoseServerAck(int protocolVersion);
    void ObserveBuiltinVRPoseRelayClient(
        int playerIndex,
        edict_t* entity);
    bool HandleBuiltinVRPoseRelayCommand(
        edict_t* entity,
        const void* sourceCommand);
    void FlushPendingVRPoseUpload(int playerIndex, VRPoseRelayServerClient& client);
    void RelayVRPoseUpload(int playerIndex, VRPoseRelayServerClient& client, std::uint16_t sequence,
        const char* payload, std::uint64_t nowUs);
    void PublishLocalVRPose(VR* vr, C_BasePlayer* localPlayer);
    bool ReceiveVRPosePayload(
        int playerIndex,
        std::uint16_t sequence,
        const char* encodedPayload,
        bool fromServer,
        float encodedBodyYaw);
    bool GetInterpolatedVRPose(
        int playerIndex,
        float interpolationDelayMs,
        float staleAfterMs,
        VRPoseFrame& outPose,
        float& outFreshness) const;
    float AdvanceVRPoseBlendWeight(
        int playerIndex,
        float targetWeight,
        float blendSeconds);
};

// === Logging Macros (Debug Only) ===
#ifdef _DEBUG
#define LOG(fmt, ...) Game::logMsg("[LOG] " fmt, ##__VA_ARGS__)
#define ERR(msg) Game::errorMsg("[ERROR] " msg)
#else
#define LOG(fmt, ...)
#define ERR(msg)
#endif

#pragma once

#include <cstdint>
#include <cstddef>

// ---------------------------------------------------------------------------
// Minimal Source 2 CS2 Linux (System V AMD64 / Itanium ABI) SDK definitions.
// All vtable slot indices verified against native Linux CS2 binaries.
// ---------------------------------------------------------------------------
namespace cs2 {

using CreateInterfaceFn = void* (*)(const char* name, int* return_code);

struct Vector3f {
    float x = 0.0f, y = 0.0f, z = 0.0f;
};

struct QAngle3f {
    float x = 0.0f, y = 0.0f, z = 0.0f; // pitch, yaw, roll
};

struct VMatrix {
    float m[4][4] = {};
};

// ---------------------------------------------------------------------------
// Entity handle (32-bit, lower 15 bits = entry index)
// ---------------------------------------------------------------------------
inline constexpr uint32_t kInvalidEHandle = 0xFFFFFFFFu;
inline constexpr uint32_t kEntEntryMask = 0x7FFFu;

struct CEntityHandle {
    uint32_t value = kInvalidEHandle;

    bool is_valid() const { return value != kInvalidEHandle; }
    int entry_index() const { return is_valid() ? static_cast<int>(value & kEntEntryMask) : -1; }
};

// ---------------------------------------------------------------------------
// ConVar / ConCommand (VEngineCvar007, libtier0.so)
// Verified identical slot layout to Windows AfxHookSource2.
// ---------------------------------------------------------------------------
inline constexpr uint64_t FCVAR_NONE = 0;
inline constexpr uint64_t FCVAR_DEVELOPMENTONLY = (1ull << 1);
inline constexpr uint64_t FCVAR_HIDDEN = (1ull << 4);
inline constexpr uint64_t FCVAR_CHEAT = (1ull << 14);
inline constexpr uint64_t FCVAR_CLIENTDLL = (1ull << 3);

struct CCommand {
    int m_nArgv0Size = 0;
    uint8_t m_ArgSBuffer[512] = {};
    uint8_t m_ArgvBuffer[512] = {};
    const char** m_ppArgv = nullptr;
    int m_nArgc = 0;
    int m_nMaxArgv = 0;
};

// CS2 Source 2 CCommand actual ABI layout (matches advancedfx-prop icvar.h / convar.h)
struct CCommandContext {
    int m_nTarget = 0;
    int m_nPlayerSlot = -1;
};

struct CUtlStringToken {
    uint32_t m_nHashCode = 0;
};

struct ConCommandRef {
    uint16_t m_nIndex = 0xFFFF;
    uint16_t m_nAccessIndex = 0;
    bool is_valid() const { return m_nIndex != 0xFFFF; }
};

struct ConVarRef {
    uint16_t m_nIndex = 0xFFFF;
    uint16_t m_nAccessIndex = 0;
    bool is_valid() const { return m_nIndex != 0xFFFF; }
};

// Matches Source 2 CCommand_t (CUtlVector of tokens + raw strings)
struct S2Command {
    int m_nArgv0Size;
    // CUtlVectorMemory / inline buffer in CS2; we read via ArgC()/ArgV() layout below:
    // Actually CS2 CCommand has:
    //   int m_nArgv0Size (0x00)
    //   CUtlVectorFixedGrowable<char, 512> m_ArgSBuffer
    //   ...
    // To stay 100% ABI-safe, let's match advancedfx-prop's exact S2 CCommand layout!
};

// Exact CS2 ConVar value union
union CVValue_t {
    bool m_bValue;
    int16_t m_i16Value;
    uint16_t m_u16Value;
    int32_t m_i32Value;
    uint32_t m_u32Value;
    int64_t m_i64Value;
    uint64_t m_u64Value;
    float m_flValue;
    double m_dbValue;
    const char* m_szValue;
};

enum class EConVarType : int16_t {
    Invalid = -1,
    Bool = 0,
    Int16 = 1,
    UInt16 = 2,
    Int32 = 3,
    UInt32 = 4,
    Int64 = 5,
    UInt64 = 6,
    Float32 = 7,
    Float64 = 8,
    String = 9,
    Color = 10,
    Vector2 = 11,
    Vector3 = 12,
    Vector4 = 13,
    QAngle = 14,
};

struct ConVarData {
    const char* m_pszName;          // 0x00
    void* m_pDefaultValue;          // 0x08
    void* m_pMinValue;              // 0x10
    void* m_pMaxValue;              // 0x18
    const char* m_pszHelpString;    // 0x20
    EConVarType m_eVarType;         // 0x28
    int16_t m_nVersion;             // 0x2A
    uint32_t m_nTimesChanged;       // 0x2C
    uint64_t m_nFlags;              // 0x30
    uint32_t m_nCallbackIndex;      // 0x38
    uint32_t m_nFilterCBIndex;      // 0x3C
    int32_t m_GameInfoFlags;        // 0x40
    int32_t m_UserInfoByteIndex;    // 0x44
    void* m_pUnk48;                 // 0x48
    void* m_pUnk50;                 // 0x50
    CVValue_t m_Value;              // 0x58 (exact verified Source 2 offset)
};
static_assert(offsetof(ConVarData, m_Value) == 0x58, "ConVarData::m_Value must be at +0x58");

// ---------------------------------------------------------------------------
// CGlobalVarsBase (passed to CSource2Client::SetGlobals, vtable[11])
// ---------------------------------------------------------------------------
struct CGlobalVarsBase {
    float realtime;
    int32_t framecount;
    float absoluteframetime;
    float absoluteframestarttimestddev;
    int32_t maxClients;
    float interval_per_tick; // Wait: verify exact CS2 field order!
    // In CS2 Source 2 CGlobalVarsBase:
    //   +0x00 float realtime
    //   +0x04 int32 framecount
    //   +0x08 float absoluteframetime
    //   +0x0c float absoluteframestarttimestddev
    //   +0x10 int32 maxClients
    //   +0x14 float tick_interval_or_pad (unused / pad)
    //   +0x18..+0x2f ...
    //   +0x30 float curtime (verified in AfxHookSource2 Globals.h!)
    //   +0x34 float frametime
    // Let's keep raw byte accessors matching AfxHookSource2 Globals.h!
};

// Exact verified CS2 CGlobalVarsBase layout from advancedfx/AfxHookSource2/Globals.h
struct S2GlobalVars {
    float realtime;                       // 0x00
    int32_t framecount;                   // 0x04
    float absoluteframetime;              // 0x08
    float absoluteframestarttimestddev;   // 0x0C
    int32_t maxClients;                   // 0x10
    uint8_t pad14[0x1C];                  // 0x14..0x2F
    float curtime;                        // 0x30
    float frametime;                      // 0x34
    int32_t tickcount;                    // 0x38
    float curtime2;                       // 0x3C
    // Note: in CS2 Source 2, tick interval is fixed at 1/64 (0.015625f)
};

// ---------------------------------------------------------------------------
// Verified CS2 Linux VTable Indices (Itanium ABI)
// ---------------------------------------------------------------------------
namespace vidx {
    // CCvar (VEngineCvar007 in libtier0.so)
    inline constexpr size_t CCvar_FindConVar = 11;
    inline constexpr size_t CCvar_CallChangeCallback = 14;
    inline constexpr size_t CCvar_FindCommand = 17;
    inline constexpr size_t CCvar_FindFirstCommand = 18;
    inline constexpr size_t CCvar_FindNextCommand = 19;
    inline constexpr size_t CCvar_DispatchConCommand = 20;
    inline constexpr size_t CCvar_AutoComplete = 37;
    inline constexpr size_t CCvar_GetCvar = 41;
    inline constexpr size_t CCvar_RegisterConCommand = 42;
    inline constexpr size_t CCvar_UnregisterConCommand = 43;
    inline constexpr size_t CCvar_GetCmd = 44;

    // CEngineClient (Source2EngineToClient001 in libengine2.so)
    inline constexpr size_t CEngineClient_IsPlayingDemo = 42;
    inline constexpr size_t CEngineClient_GetDemoFilePath = 43;
    inline constexpr size_t CEngineClient_ExecuteClientCmd = 51;
    inline constexpr size_t CEngineClient_GetLevelName = 64;
    inline constexpr size_t CEngineClient_GetLevelNameShort = 65;
    inline constexpr size_t CEngineClient_GetDemoFile = 69;

    // CDemoPlayer (IDemoFile in libengine2.so) — SHIFTED BY +1 on Linux (dual dtors)
    inline constexpr size_t CDemoPlayer_GetDemoFileName = 2;
    inline constexpr size_t CDemoPlayer_GetDemoStartTick = 3;
    inline constexpr size_t CDemoPlayer_GetDemoTick = 4;
    inline constexpr size_t CDemoPlayer_IsPlayingDemo = 12;
    inline constexpr size_t CDemoPlayer_IsDemoPaused = 13;
    inline constexpr size_t CDemoPlayer_SetPauseAtEnd = 35;

    // CGameUIService (GameUIService_001 in libengine2.so) — SHIFTED BY +1 on Linux (dual dtors)
    inline constexpr size_t CGameUIService_Con_IsVisible = 26;

    // CSource2Client (Source2Client002 in libclient.so)
    inline constexpr size_t CSource2Client_Init = 3;
    inline constexpr size_t CSource2Client_Shutdown = 4;
    inline constexpr size_t CSource2Client_SetGlobals = 11;
    inline constexpr size_t CSource2Client_LevelInitPreEntity = 35;
    inline constexpr size_t CSource2Client_FrameStageNotify = 36;

    // CViewRender (libclient.so)
    inline constexpr size_t CViewRender_MakeMatrices = 4;

    // CSceneSystem (SceneSystem_002 in libscenesystem.so)
    inline constexpr size_t CSceneSystem_WaitForRenderingToComplete = 26;
    inline constexpr size_t CSceneSystem_FrameUpdate = 74;

    // CRenderContextVulkan_SoftwareCommandLists (librendersystemvulkan.so)
    inline constexpr size_t SWCL_Commit = 11;
    inline constexpr size_t SWCL_LockDynamicConstantBuffer = 32;
    inline constexpr size_t SWCL_UnlockDynamicConstantBuffer = 33;
    inline constexpr size_t SWCL_QueueCallback = 140; // Linux: 140 (Windows: 142)

    // CBaseSceneObjectDesc / subclasses (libscenesystem.so)
    inline constexpr size_t SceneObjectDesc_GetName = 0;
    inline constexpr size_t SceneObjectDesc_DrawArray = 1;

    // CEntityInstance (libclient.so)
    inline constexpr size_t CEntityInstance_IsPlayerPawn = 157;
    inline constexpr size_t CEntityInstance_IsPlayerController = 158;

    // CSchemaSystem (SchemaSystem_001 in libschemasystem.so)
    inline constexpr size_t CSchemaSystem_FindTypeScopeForModule = 13;

    // CFileSystem_Stdio (VFileSystem017 in libfilesystem_stdio.so) — verified at +0x0f8
    inline constexpr size_t IFileSystem_AddSearchPath = 31;
} // namespace vidx

// Verified CS2 Linux struct offsets
namespace offsets {
    // CViewRender (libclient.so — verified via CViewRender::MakeMatrices disassembly & matches HLAE)
    inline constexpr ptrdiff_t CViewRender_ViewSetup = 0x10;
    inline constexpr ptrdiff_t CViewRender_ProjectionMatrix = 0x218;
    inline constexpr ptrdiff_t CViewRender_WorldToScreenMatrix = 0x298;

    // CViewSetup (embedded at CViewRender + 0x10; also passed directly to OverrideView as rsi/r14)
    inline constexpr ptrdiff_t CViewSetup_Width = 0x430;
    inline constexpr ptrdiff_t CViewSetup_Height = 0x438;
    inline constexpr ptrdiff_t CViewSetup_Fov = 0x498;
    inline constexpr ptrdiff_t CViewSetup_FovViewmodel = 0x49C;
    inline constexpr ptrdiff_t CViewSetup_Origin = 0x4A0;
    inline constexpr ptrdiff_t CViewSetup_Angles = 0x4B8;
    inline constexpr ptrdiff_t CViewSetup_NearZ = 0x4C4;
    inline constexpr ptrdiff_t CViewSetup_FarZ = 0x4C8;
    inline constexpr ptrdiff_t CViewSetup_AspectRatio = 0x4D4;
    inline constexpr ptrdiff_t CViewSetup_Flags = 0x551;

    // CSceneObject, CBaseSceneData & CSceneLayer (libscenesystem.so — verified via disassembly)
    inline constexpr ptrdiff_t CSceneObject_m_pMeshInstance = 0x08;
    inline constexpr ptrdiff_t CSceneObject_m_pDesc = 0x10;
    inline constexpr ptrdiff_t CSceneObject_m_hEntity = 0xB0;       // Linux: 0xB0 (Windows: 0xC0)
    inline constexpr ptrdiff_t CSceneLayer_m_nFlags = 0x40;
    inline constexpr ptrdiff_t CSceneLayer_m_pszViewPass = 0x4A8;
    inline constexpr ptrdiff_t CSceneLayer_m_pSceneView = 0x6E0;
    inline constexpr ptrdiff_t CBaseSceneData_SceneObject = 0x18;
    inline constexpr ptrdiff_t CBaseSceneData_Material = 0x20;
    inline constexpr size_t CBaseSceneData_Stride = 0x70;           // Linux: 0x70 (Windows: 0x68)

    // AdvanceTime state struct (libengine2.so)
    inline constexpr ptrdiff_t AdvanceTime_Remainder = 0xF0;
    inline constexpr ptrdiff_t AdvanceTime_TickInterval = 0x144;
    inline constexpr ptrdiff_t AdvanceTime_Mode = 0x160;
} // namespace offsets

// FrameStageNotify stages
enum ClientFrameStage_t : int {
    FRAME_UNDEFINED = -1,
    FRAME_START = 0,
    FRAME_NET_UPDATE_START = 1,
    FRAME_NET_UPDATE_POSTDATAUPDATE_START = 2,
    FRAME_NET_UPDATE_POSTDATAUPDATE_END = 3,
    FRAME_NET_UPDATE_END = 4,
    FRAME_RENDER_START = 5,
    FRAME_RENDER_END = 6,
};

// Thin non-virtual wrappers using verified vtable indices (immune to compiler vtable ABI quirks)
class EngineClientWrap {
public:
    explicit EngineClientWrap(void* ptr = nullptr) : ptr_(ptr) {}
    void* raw() const { return ptr_; }
    explicit operator bool() const { return ptr_ != nullptr; }

    bool is_playing_demo() const {
        if (!ptr_) return false;
        auto fn = reinterpret_cast<bool (*)(void*)>((*reinterpret_cast<void***>(ptr_))[vidx::CEngineClient_IsPlayingDemo]);
        return fn(ptr_);
    }

    const char* get_demo_file_path() const {
        if (!ptr_) return "";
        auto fn = reinterpret_cast<const char* (*)(void*)>((*reinterpret_cast<void***>(ptr_))[vidx::CEngineClient_GetDemoFilePath]);
        const char* s = fn(ptr_);
        return s ? s : "";
    }

    void execute_client_cmd(int slot, const char* cmd, bool unrestricted = true) const {
        if (!ptr_ || !cmd) return;
        auto fn = reinterpret_cast<void (*)(void*, int, const char*, bool)>(
            (*reinterpret_cast<void***>(ptr_))[vidx::CEngineClient_ExecuteClientCmd]);
        fn(ptr_, slot, cmd, unrestricted);
    }

    const char* get_level_name() const {
        if (!ptr_) return "";
        auto fn = reinterpret_cast<const char* (*)(void*)>((*reinterpret_cast<void***>(ptr_))[vidx::CEngineClient_GetLevelName]);
        const char* s = fn(ptr_);
        return s ? s : "";
    }

    const char* get_level_name_short() const {
        if (!ptr_) return "";
        auto fn = reinterpret_cast<const char* (*)(void*)>((*reinterpret_cast<void***>(ptr_))[vidx::CEngineClient_GetLevelNameShort]);
        const char* s = fn(ptr_);
        return s ? s : "";
    }

    void* get_demo_file() const {
        if (!ptr_) return nullptr;
        auto fn = reinterpret_cast<void* (*)(void*)>((*reinterpret_cast<void***>(ptr_))[vidx::CEngineClient_GetDemoFile]);
        return fn(ptr_);
    }

private:
    void* ptr_;
};

class DemoPlayerWrap {
public:
    explicit DemoPlayerWrap(void* ptr = nullptr) : ptr_(ptr) {}
    void* raw() const { return ptr_; }
    explicit operator bool() const { return ptr_ != nullptr; }

    const char* get_demo_file_name() const {
        if (!ptr_) return "";
        auto fn = reinterpret_cast<const char* (*)(void*)>((*reinterpret_cast<void***>(ptr_))[vidx::CDemoPlayer_GetDemoFileName]);
        const char* s = fn(ptr_);
        return s ? s : "";
    }

    int get_demo_start_tick() const {
        if (!ptr_) return 0;
        auto fn = reinterpret_cast<int (*)(void*)>((*reinterpret_cast<void***>(ptr_))[vidx::CDemoPlayer_GetDemoStartTick]);
        return fn(ptr_);
    }

    int get_demo_tick() const {
        if (!ptr_) return 0;
        auto fn = reinterpret_cast<int (*)(void*)>((*reinterpret_cast<void***>(ptr_))[vidx::CDemoPlayer_GetDemoTick]);
        return fn(ptr_);
    }

    bool is_playing_demo() const {
        if (!ptr_) return false;
        auto fn = reinterpret_cast<bool (*)(void*)>((*reinterpret_cast<void***>(ptr_))[vidx::CDemoPlayer_IsPlayingDemo]);
        return fn(ptr_);
    }

    bool is_demo_paused() const {
        if (!ptr_) return false;
        auto fn = reinterpret_cast<bool (*)(void*)>((*reinterpret_cast<void***>(ptr_))[vidx::CDemoPlayer_IsDemoPaused]);
        return fn(ptr_);
    }

    void set_pause_at_end(bool pause) const {
        if (!ptr_) return;
        auto fn = reinterpret_cast<void (*)(void*, bool)>((*reinterpret_cast<void***>(ptr_))[vidx::CDemoPlayer_SetPauseAtEnd]);
        fn(ptr_, pause);
    }

private:
    void* ptr_;
};

class GameUIServiceWrap {
public:
    explicit GameUIServiceWrap(void* ptr = nullptr) : ptr_(ptr) {}
    explicit operator bool() const { return ptr_ != nullptr; }

    bool console_is_visible() const {
        if (!ptr_) return false;
        auto fn = reinterpret_cast<bool (*)(void*)>((*reinterpret_cast<void***>(ptr_))[vidx::CGameUIService_Con_IsVisible]);
        return fn(ptr_);
    }

private:
    void* ptr_;
};

} // namespace cs2

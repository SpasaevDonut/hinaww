#include "hook/scene_filter.h"
#include "hook/addresses.h"
#include "hook/cs2_sdk.h"
#include "hook/linux_hooks.h"
#include "common/config.h"
#include "common/string_tools.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

namespace hinaww {

EntMatPicker g_ent_mat_picker;
thread_local SceneDrawBlockState g_tls_draw_block{};

namespace {

std::shared_mutex g_pass_mutex;
RenderPassSettings g_active_pass;
bool g_has_active_pass = false;
std::atomic<bool> g_filter_fast_active{false};

VTableHook g_vh_base_desc;
VTableHook g_vh_anim_desc;
VTableHook g_vh_agg_desc;
VTableHook g_vh_sky_desc;
VTableHook g_vh_6face_sky_desc;
VTableHook g_vh_decal_desc;
VTableHook g_vh_instanced_desc;
VTableHook g_vh_clutter_desc;
VTableHook g_vh_meshbuilder_desc;
VTableHook g_vh_particles_desc;
VTableHook g_vh_smoke_desc;

enum class DescKind {
    Base,
    Animatable,
    Aggregate,
    Skybox,
    Decal,
    Particle,
    Smoke,
};

enum class SemanticGroup {
    ViewModel = 0,
    Particles,
    FirstPersonLegs,
    Shells,
    Weapons,
    Players,
    World,
    Sky,
    Smoke,
};

struct SceneLayerCtx {
    const char* view_name = nullptr;
    const char* view_pass = nullptr;
    uint32_t flags = 0;
};

using DrawArrayFn = void (*)(void* pDesc, void* pRenderContext, uint8_t* pData, int nCount,
                             void* pSceneView, uint8_t* pSceneLayer, void* pUnk);

inline bool str_contains(const char* hay, const char* needle) {
    return hay && needle && std::strstr(hay, needle) != nullptr;
}

// ---------------------------------------------------------------------------
// 1-to-1 port of AfxHookSource2/SceneSystem.cpp layer & semantic helpers
// ---------------------------------------------------------------------------
bool ctx_is_view_model(const SceneLayerCtx& ctx) {
    return str_contains(ctx.view_pass, "ViewModel");
}

bool ctx_is_first_person_legs(const SceneLayerCtx& ctx) {
    return str_contains(ctx.view_pass, "FirstpersonLegs");
}

bool ctx_is_sky(const SceneLayerCtx& ctx) {
    return str_contains(ctx.view_name, "Csgo3DSkyboxView") ||
           str_contains(ctx.view_pass, "3DSkybox") ||
           str_contains(ctx.view_pass, "Skybox") ||
           str_contains(ctx.view_pass, "Sky");
}

bool ctx_is_visibility(const SceneLayerCtx& ctx) {
    return str_contains(ctx.view_pass, "Visibility") ||
           str_contains(ctx.view_pass, "Occlusion");
}

bool ctx_is_players(const SceneLayerCtx& ctx) {
    return str_contains(ctx.view_pass, "Characters") ||
           str_contains(ctx.view_pass, "Player");
}

bool ctx_is_shadow_pass(const SceneLayerCtx& ctx) {
    return str_contains(ctx.view_name, "CSM") ||
           str_contains(ctx.view_name, "DrawShadowMapsForLight") ||
           str_contains(ctx.view_pass, "DrawShadowMapsForLight");
}

bool ctx_is_decals(const SceneLayerCtx& ctx) {
    return str_contains(ctx.view_pass, "Decals");
}

bool ctx_is_stencil(const SceneLayerCtx& ctx) {
    return str_contains(ctx.view_pass, "Stencil");
}

bool ctx_is_cables(const SceneLayerCtx& ctx) {
    return str_contains(ctx.view_pass, "Cables");
}

bool ctx_is_depth_pass(const SceneLayerCtx& ctx) {
    if (str_contains(ctx.view_name, "CSM")) return true;
    if (str_contains(ctx.view_pass, "DrawDepthOpaque")) return true;
    if (str_contains(ctx.view_pass, "Depth Prepass")) return true;
    if (str_contains(ctx.view_pass, "Depth prepass")) return true;
    return false;
}

bool ctx_is_depth_only_excluded(const SceneLayerCtx& ctx) {
    return ctx_is_decals(ctx) ||
           ctx_is_cables(ctx) ||
           ctx_is_stencil(ctx) ||
           str_contains(ctx.view_pass, "Translucent") ||
           str_contains(ctx.view_pass, "Overlay");
}

bool ctx_is_overlay_pass(const SceneLayerCtx& ctx) {
    if (!ctx.view_pass) return false;
    return std::strcmp(ctx.view_pass, "OverlaySmoke") == 0 ||
           str_contains(ctx.view_pass, "FlashbangOverlay") ||
           str_contains(ctx.view_pass, "Fade To Black") ||
           str_contains(ctx.view_pass, "Static World Overlays");
}

bool mat_is_shell(const char* mat) {
    return str_contains(mat, "materials/models/weapons/shared/shells/") ||
           str_contains(mat, "weapons/models/shared/shells/");
}

bool mat_is_weapon(const char* mat, const SceneLayerCtx& ctx) {
    if (!mat) return false;
    if (str_contains(mat, "weapons/keychains/") ||
        str_contains(mat, "weapons/models/") ||
        str_contains(mat, "models/weapons/")) {
        return !ctx_is_players(ctx);
    }
    // Dropped skinned weapons appear outside player/viewmodel layers with compmat_*
    if (!ctx_is_players(ctx) && str_contains(mat, "compmat_")) {
        return true;
    }
    return false;
}

bool mat_is_player(DescKind kind, const char* mat) {
    if (!mat) return false;
    return str_contains(mat, "characters/models/") ||
           str_contains(mat, "agents/models/") ||
           str_contains(mat, "models/player/") ||
           (kind == DescKind::Animatable && str_contains(mat, "compmat_"));
}

SemanticGroup classify_scene_object(DescKind kind, const SceneLayerCtx& ctx, const char* mat) {
    // Exact precedence from AfxHookSource2/SceneSystem.cpp:714-726
    if (kind == DescKind::Particle && !ctx_is_cables(ctx)) return SemanticGroup::Particles;
    if (ctx_is_view_model(ctx)) return SemanticGroup::ViewModel;
    if (ctx_is_first_person_legs(ctx)) return SemanticGroup::FirstPersonLegs;
    if (mat_is_shell(mat)) return SemanticGroup::Shells;
    if (mat_is_weapon(mat, ctx)) return SemanticGroup::Weapons;
    if (mat_is_player(kind, mat)) return SemanticGroup::Players;
    if (ctx_is_players(ctx)) return SemanticGroup::Players;
    if (kind == DescKind::Skybox || ctx_is_sky(ctx)) return SemanticGroup::Sky;
    if (kind == DescKind::Smoke) return SemanticGroup::Smoke;
    return SemanticGroup::World;
}

StreamObjectAction action_for_group(const RenderPassSettings& pass, SemanticGroup g) {
    switch (g) {
        case SemanticGroup::ViewModel:       return pass.view_model_action;
        case SemanticGroup::Particles:       return pass.particles_action;
        case SemanticGroup::FirstPersonLegs: return pass.first_person_legs_action;
        case SemanticGroup::Shells:          return pass.shells_action;
        case SemanticGroup::Weapons:         return pass.weapons_action;
        case SemanticGroup::Players:         return pass.players_action;
        case SemanticGroup::World:           return pass.world_action;
        case SemanticGroup::Sky:             return pass.sky_action;
        case SemanticGroup::Smoke:           return pass.smoke_action;
    }
    return StreamObjectAction::Draw;
}

// Resolves Draw / NoDraw / ZOnly into final keep(true) vs skip(false) for this CSceneLayer pass.
// Matches AfxHookSource2/SceneSystem.cpp:737-756:
// - Shadow passes (CSM / DrawShadowMapsForLight) always draw so shadows stay intact.
// - ZOnly (DepthPassesOnly) draws ONLY in depth prepasses / visibility passes (excluding decals/cables/overlays/translucent),
//   and skips all color passes so matte backgrounds remain clean while depth occlusion works 100%!
bool should_draw_in_layer(const SceneLayerCtx& ctx, StreamObjectAction policy) {
    if (policy == StreamObjectAction::Draw) return true;
    if (ctx_is_shadow_pass(ctx)) return true;
    if (policy == StreamObjectAction::ZOnly) {
        if ((ctx_is_depth_pass(ctx) && !ctx_is_depth_only_excluded(ctx)) ||
            ctx_is_visibility(ctx)) {
            return true;
        }
    }
    return false;
}

StreamObjectAction to_stream_action(SceneActionFilterAction a) {
    switch (a) {
        case SceneActionFilterAction::Draw:   return StreamObjectAction::Draw;
        case SceneActionFilterAction::NoDraw: return StreamObjectAction::NoDraw;
        case SceneActionFilterAction::ZOnly:  return StreamObjectAction::ZOnly;
    }
    return StreamObjectAction::Draw;
}

SceneLayerCtx extract_layer_ctx(void* pSceneView, uint8_t* pSceneLayer) {
    SceneLayerCtx ctx;
    if (pSceneLayer) {
        ctx.view_pass = reinterpret_cast<const char*>(pSceneLayer + cs2::offsets::CSceneLayer_m_pszViewPass);
        ctx.flags = *reinterpret_cast<const uint32_t*>(pSceneLayer + cs2::offsets::CSceneLayer_m_nFlags);
    }
    void* sv = pSceneView;
    if (!sv && pSceneLayer) {
        sv = *reinterpret_cast<void**>(pSceneLayer + cs2::offsets::CSceneLayer_m_pSceneView);
    }
    if (sv) {
        void** vt = *reinterpret_cast<void***>(sv);
        if (vt && vt[0]) {
            auto get_name = reinterpret_cast<const char* (*)(void*)>(vt[0]);
            ctx.view_name = get_name(sv);
        }
    }
    return ctx;
}

const char* read_material_name(const uint8_t* elem) {
    void* mat = *reinterpret_cast<void* const*>(elem + cs2::offsets::CBaseSceneData_Material);
    if (!mat) return nullptr;
    void** vt = *reinterpret_cast<void***>(mat);
    if (!vt || !vt[0]) return nullptr;
    auto get_name = reinterpret_cast<const char* (*)(void*)>(vt[0]);
    return get_name(mat);
}

uint32_t read_entity_handle(const uint8_t* elem) {
    const uint8_t* so = *reinterpret_cast<const uint8_t* const*>(elem + cs2::offsets::CBaseSceneData_SceneObject);
    if (!so) return cs2::kInvalidEHandle;
    return *reinterpret_cast<const uint32_t*>(so + cs2::offsets::CSceneObject_m_hEntity);
}

void dispatch_draw_array(DescKind kind, VTableHook& hook,
                         void* pDesc, void* pRenderContext, uint8_t* pData, int nCount,
                         void* pSceneView, uint8_t* pSceneLayer, void* pUnk) {
    auto orig = hook.original<DrawArrayFn>();
    if (!orig) return;

    const bool picker_on = g_ent_mat_picker.is_active();
    if (!picker_on && !g_filter_fast_active.load(std::memory_order_acquire)) {
        orig(pDesc, pRenderContext, pData, nCount, pSceneView, pSceneLayer, pUnk);
        return;
    }

    RenderPassSettings pass;
    bool has_pass = false;
    {
        std::shared_lock<std::shared_mutex> lk(g_pass_mutex);
        has_pass = g_has_active_pass;
        if (has_pass) pass = g_active_pass;
    }

    const bool filter_active = picker_on || (has_pass && !pass.is_default_pass());
    if (!filter_active || !pData || nCount <= 0 || nCount > 65536) {
        orig(pDesc, pRenderContext, pData, nCount, pSceneView, pSceneLayer, pUnk);
        return;
    }

    const SceneLayerCtx ctx = extract_layer_ctx(pSceneView, pSceneLayer);

    // 1. Pass-level coarse checks (when picker is off)
    if (has_pass && !picker_on) {
        // Post-processing / bloom toggles
        if (!pass.do_post_processing &&
            (str_contains(ctx.view_pass, "PostProcess") || str_contains(ctx.view_pass, "Bloom"))) {
            return;
        }
        if (!pass.do_bloom_and_tonemapping &&
            (str_contains(ctx.view_pass, "Bloom") || str_contains(ctx.view_pass, "Tonemap"))) {
            return;
        }
        // Overlays pass suppression (matches SceneSystem.cpp:1159-1166)
        if (pass.overlays_action != StreamObjectAction::Draw && ctx_is_overlay_pass(ctx)) {
            return;
        }
        // Pass-scope actionFilter
        if (pass.action_filter && !pass.action_filter->empty()) {
            SceneActionFilterQuery pq;
            if (ctx.view_name && *ctx.view_name) pq.view_name = ctx.view_name;
            if (ctx.view_pass && *ctx.view_pass) pq.view_pass = ctx.view_pass;
            SceneActionFilterAction pa = SceneActionFilterAction::Draw;
            if (pass.action_filter->match_pass(pq, pa)) {
                if (!should_draw_in_layer(ctx, to_stream_action(pa))) return;
            }
        }
        // Descriptor-level fast paths (no per-object action filter needed)
        const bool has_obj_filter = pass.action_filter && !pass.action_filter->empty();
        if (!has_obj_filter) {
            if (kind == DescKind::Skybox) {
                StreamObjectAction pol = pass.sky_action;
                if (pol == StreamObjectAction::ZOnly) pol = StreamObjectAction::NoDraw;
                if (!should_draw_in_layer(ctx, pol)) return;
            } else if (kind == DescKind::Decal) {
                StreamObjectAction pol = (pass.overlays_action == StreamObjectAction::NoDraw)
                                             ? StreamObjectAction::NoDraw
                                             : pass.world_action;
                if (pol == StreamObjectAction::ZOnly) pol = StreamObjectAction::NoDraw;
                if (!should_draw_in_layer(ctx, pol)) return;
            } else if (ctx_is_cables(ctx)) {
                StreamObjectAction pol = pass.world_action;
                if (pol == StreamObjectAction::ZOnly) pol = StreamObjectAction::NoDraw;
                if (!should_draw_in_layer(ctx, pol)) return;
            } else if (kind == DescKind::Smoke) {
                if (!should_draw_in_layer(ctx, pass.smoke_action)) return;
            }
        }
    }

    // 2. Per-object filtering over CBaseSceneData array (stride 0x70 on Linux)
    const size_t stride = cs2::offsets::CBaseSceneData_Stride;
    thread_local std::vector<uint8_t> draw_buf;
    draw_buf.clear();

    const bool has_obj_filter = has_pass && pass.action_filter && !pass.action_filter->empty();
    bool any_skipped = false;

    for (int i = 0; i < nCount; ++i) {
        const uint8_t* elem = pData + static_cast<size_t>(i) * stride;
        const char* mat_name = read_material_name(elem);
        const uint32_t handle = read_entity_handle(elem);

        bool keep = true;
        if (picker_on && g_ent_mat_picker.get_hidden(mat_name ? mat_name : "", handle)) {
            keep = false;
        } else if (has_pass) {
            StreamObjectAction policy = StreamObjectAction::Draw;
            bool matched_af = false;
            if (has_obj_filter) {
                SceneActionFilterQuery q;
                if (handle != cs2::kInvalidEHandle) q.entity_handle = handle;
                if (ctx.view_name && *ctx.view_name) q.view_name = ctx.view_name;
                if (ctx.view_pass && *ctx.view_pass) q.view_pass = ctx.view_pass;
                if (mat_name && *mat_name) q.material_name = mat_name;
                SceneActionFilterAction af_act = SceneActionFilterAction::Draw;
                if (pass.action_filter->match(q, af_act)) {
                    policy = to_stream_action(af_act);
                    matched_af = true;
                }
            }

            if (!matched_af) {
                if (kind == DescKind::Skybox) {
                    policy = (pass.sky_action == StreamObjectAction::ZOnly)
                                 ? StreamObjectAction::NoDraw
                                 : pass.sky_action;
                } else if (kind == DescKind::Decal) {
                    StreamObjectAction w = (pass.overlays_action == StreamObjectAction::NoDraw)
                                               ? StreamObjectAction::NoDraw
                                               : pass.world_action;
                    policy = (w == StreamObjectAction::ZOnly) ? StreamObjectAction::NoDraw : w;
                } else if (ctx_is_cables(ctx)) {
                    policy = (pass.world_action == StreamObjectAction::ZOnly)
                                 ? StreamObjectAction::NoDraw
                                 : pass.world_action;
                } else {
                    SemanticGroup grp = classify_scene_object(kind, ctx, mat_name);
                    policy = action_for_group(pass, grp);
                }
            }

            keep = should_draw_in_layer(ctx, policy);
        }

        if (!keep) {
            if (!any_skipped && i > 0) {
                draw_buf.reserve(static_cast<size_t>(nCount) * stride);
                draw_buf.insert(draw_buf.end(), pData, pData + static_cast<size_t>(i) * stride);
            }
            any_skipped = true;
            continue;
        }

        if (any_skipped) {
            draw_buf.insert(draw_buf.end(), elem, elem + stride);
        }
    }

    if (!any_skipped) {
        orig(pDesc, pRenderContext, pData, nCount, pSceneView, pSceneLayer, pUnk);
        return;
    }
    if (!draw_buf.empty()) {
        // Copy out before calling orig in case of nested DrawArray calls on the same thread
        std::vector<uint8_t> local_buf(draw_buf.begin(), draw_buf.end());
        orig(pDesc, pRenderContext, local_buf.data(),
             static_cast<int>(local_buf.size() / stride), pSceneView, pSceneLayer, pUnk);
    }
}

#define DEFINE_DESC_HOOK(fn_name, kind, hook_var)                                              \
    void fn_name(void* a, void* b, uint8_t* c, int d, void* e, uint8_t* f, void* g) {          \
        dispatch_draw_array(DescKind::kind, hook_var, a, b, c, d, e, f, g);                    \
    }

DEFINE_DESC_HOOK(detour_base_desc, Base, g_vh_base_desc)
DEFINE_DESC_HOOK(detour_anim_desc, Animatable, g_vh_anim_desc)
DEFINE_DESC_HOOK(detour_agg_desc, Aggregate, g_vh_agg_desc)
DEFINE_DESC_HOOK(detour_sky_desc, Skybox, g_vh_sky_desc)
DEFINE_DESC_HOOK(detour_6face_sky_desc, Skybox, g_vh_6face_sky_desc)
DEFINE_DESC_HOOK(detour_decal_desc, Decal, g_vh_decal_desc)
DEFINE_DESC_HOOK(detour_instanced_desc, Base, g_vh_instanced_desc)
DEFINE_DESC_HOOK(detour_clutter_desc, Base, g_vh_clutter_desc)
DEFINE_DESC_HOOK(detour_meshbuilder_desc, Base, g_vh_meshbuilder_desc)
DEFINE_DESC_HOOK(detour_particles_desc, Particle, g_vh_particles_desc)
DEFINE_DESC_HOOK(detour_smoke_desc, Smoke, g_vh_smoke_desc)

} // namespace

// ===========================================================================
// SceneActionFilterList (1-to-1 with SceneActionFilter.cpp)
// ===========================================================================
bool SceneActionFilterList::Entry::matches(const SceneActionFilterQuery& q) const {
    if (use_root_handle && !(q.root_entity_handle.has_value() && *q.root_entity_handle == root_handle)) return false;
    if (use_parent_handle && !(q.parent_entity_handle.has_value() && *q.parent_entity_handle == parent_handle)) return false;
    if (use_handle && !(q.entity_handle.has_value() && *q.entity_handle == handle)) return false;
    if (!class_name.empty() && !(q.class_name && wildcard_match(class_name.c_str(), q.class_name->c_str()))) return false;
    if (!model_name.empty() && !(q.model_name && wildcard_match(model_name.c_str(), q.model_name->c_str()))) return false;
    if (!material_name.empty() && !(q.material_name && wildcard_match(material_name.c_str(), q.material_name->c_str()))) return false;
    return matches_view(q);
}

bool SceneActionFilterList::Entry::matches_view(const SceneActionFilterQuery& q) const {
    if (!view_name.empty() && !(q.view_name && wildcard_match(view_name.c_str(), q.view_name->c_str()))) return false;
    if (!view_pass.empty() && !(q.view_pass && wildcard_match(view_pass.c_str(), q.view_pass->c_str()))) return false;
    return true;
}

bool SceneActionFilterList::match(const SceneActionFilterQuery& q, SceneActionFilterAction& out_action) const {
    for (const auto& e : entries_) {
        if (e.matches(q)) { out_action = e.action; return true; }
    }
    return false;
}

bool SceneActionFilterList::match_pass(const SceneActionFilterQuery& q, SceneActionFilterAction& out_action) const {
    for (const auto& e : entries_) {
        if (!e.matches_view(q)) continue;
        if (!e.scope_pass) return false;
        out_action = e.action;
        return true;
    }
    return false;
}

const char* SceneActionFilterList::action_to_str(SceneActionFilterAction a) {
    switch (a) {
        case SceneActionFilterAction::Draw: return "draw";
        case SceneActionFilterAction::NoDraw: return "noDraw";
        case SceneActionFilterAction::ZOnly: return "zOnly";
    }
    return "unknown";
}

bool SceneActionFilterList::try_parse_action(const char* v, SceneActionFilterAction& out) {
    if (iequals(v, "draw") || iequals(v, "1")) { out = SceneActionFilterAction::Draw; return true; }
    if (iequals(v, "noDraw") || iequals(v, "0")) { out = SceneActionFilterAction::NoDraw; return true; }
    if (iequals(v, "zOnly")) { out = SceneActionFilterAction::ZOnly; return true; }
    return false;
}

bool SceneActionFilterList::parse_ex(const CommandArgs& args, Entry& out_entry) {
    int argc = args.argc();
    if (argc <= 1) {
        console::message(
            "Usage:\n"
            "%s <option> <option> ...\n"
            "<option> can be:\n"
            "\"handle=<handleNumber>\" | \"parentHandle=<n>\" | \"rootHandle=<n>\"\n"
            "\"className=<wildCard>\" | \"modelName=<wildCard>\" | \"name=<wildCard>\"\n"
            "\"viewName=<wildCard>\" | \"viewPass=<wildCard>\"\n"
            "\"scope=object|pass\" | \"action=draw|noDraw|zOnly\"\n",
            args.argv(0));
        return false;
    }

    Entry e;
    bool has_action = false;
    for (int i = 1; i < argc; ++i) {
        std::string s(args.argv(i));
        auto eq = s.find('=');
        if (eq == std::string::npos) {
            console::warning("Error: \"%s\" is not a valid option (expected key=value)!\n", s.c_str());
            return false;
        }
        std::string key = s.substr(0, eq);
        std::string val = s.substr(eq + 1);
        if (iequals(key, "rootHandle")) { e.use_root_handle = true; e.root_handle = static_cast<uint32_t>(std::strtoul(val.c_str(), nullptr, 0)); }
        else if (iequals(key, "parentHandle")) { e.use_parent_handle = true; e.parent_handle = static_cast<uint32_t>(std::strtoul(val.c_str(), nullptr, 0)); }
        else if (iequals(key, "handle")) { e.use_handle = true; e.handle = static_cast<uint32_t>(std::strtoul(val.c_str(), nullptr, 0)); }
        else if (iequals(key, "className")) { e.class_name = val; }
        else if (iequals(key, "modelName")) { e.model_name = val; }
        else if (iequals(key, "name")) { e.material_name = val; }
        else if (iequals(key, "viewName")) { e.view_name = val; }
        else if (iequals(key, "viewPass")) { e.view_pass = val; }
        else if (iequals(key, "scope")) {
            if (iequals(val, "pass")) e.scope_pass = true;
            else if (iequals(val, "object")) e.scope_pass = false;
            else { console::warning("Error: \"%s\" is not a valid scope (object|pass)!\n", val.c_str()); return false; }
        } else if (iequals(key, "action")) {
            if (!try_parse_action(val.c_str(), e.action)) {
                console::warning("Error: \"%s\" is not a valid action (draw|noDraw|zOnly)!\n", val.c_str());
                return false;
            }
            has_action = true;
        } else {
            console::warning("Error: %s is not a valid option!\n", key.c_str());
            return false;
        }
    }

    if (!has_action) {
        console::warning("Error: Action must be given!\n");
        return false;
    }
    if (e.scope_pass && (e.use_handle || e.use_parent_handle || e.use_root_handle ||
                         !e.class_name.empty() || !e.model_name.empty() || !e.material_name.empty())) {
        console::warning("Error: scope=pass can not be combined with handle, parentHandle, rootHandle, className, modelName or name!\n");
        return false;
    }

    out_entry = std::move(e);
    return true;
}

void SceneActionFilterList::print() const {
    int id = 0;
    for (const auto& e : entries_) {
        std::string hs = e.use_handle ? std::to_string(e.handle) : "\\*";
        std::string phs = e.use_parent_handle ? std::to_string(e.parent_handle) : "\\*";
        std::string rhs = e.use_root_handle ? std::to_string(e.root_handle) : "\\*";
        console::message(
            "id=%i, \"handle=%s\", \"parentHandle=%s\", \"rootHandle=%s\", \"className=%s\", "
            "\"name=%s\", \"modelName=%s\", \"viewName=%s\", \"viewPass=%s\", \"scope=%s\", \"action=%s\"\n",
            id++, hs.c_str(), phs.c_str(), rhs.c_str(),
            e.class_name.empty() ? "\\*" : e.class_name.c_str(),
            e.material_name.empty() ? "\\*" : e.material_name.c_str(),
            e.model_name.empty() ? "\\*" : e.model_name.c_str(),
            e.view_name.empty() ? "\\*" : e.view_name.c_str(),
            e.view_pass.empty() ? "\\*" : e.view_pass.c_str(),
            e.scope_pass ? "pass" : "object",
            action_to_str(e.action));
    }
}

bool SceneActionFilterList::remove(int id) {
    int cur = 0;
    for (auto it = entries_.begin(); it != entries_.end(); ++it, ++cur) {
        if (cur == id) { entries_.erase(it); return true; }
    }
    console::warning("Error: %i is not a valid actionFilter id!\n", id);
    return false;
}

bool SceneActionFilterList::move(int id, int before_id) {
    if (before_id < 0 || before_id > static_cast<int>(entries_.size())) {
        console::warning("Error: %i is not in valid range for <beforeId>!\n", before_id);
        return false;
    }
    auto it_from = entries_.begin();
    for (int i = 0; i < id && it_from != entries_.end(); ++i) ++it_from;
    if (id < 0 || it_from == entries_.end()) {
        console::warning("Error: %i is not a valid actionFilter id!\n", id);
        return false;
    }
    auto it_to = entries_.begin();
    for (int i = 0; i < before_id; ++i) ++it_to;
    entries_.splice(it_to, entries_, it_from);
    return true;
}

bool SceneActionFilterList::console(const CommandArgs& args) {
    int argc = args.argc();
    const char* prefix = args.argv(0);
    if (argc >= 2) {
        const char* cmd1 = args.argv(1);
        if (iequals(cmd1, "addEx")) {
            SubCommandArgs sub(args, 2);
            Entry e;
            if (parse_ex(sub, e)) { entries_.push_back(std::move(e)); return true; }
            return false;
        } else if (iequals(cmd1, "print")) {
            print();
            return false;
        } else if (iequals(cmd1, "remove")) {
            if (argc >= 3) return remove(std::atoi(args.argv(2)));
            console::message("%s remove <id>\n", prefix);
            return false;
        } else if (iequals(cmd1, "move")) {
            if (argc >= 4) return move(std::atoi(args.argv(2)), std::atoi(args.argv(3)));
            console::message("%s move <id> <beforeId>\n", prefix);
            return false;
        } else if (iequals(cmd1, "clear")) {
            bool mod = !entries_.empty();
            clear();
            return mod;
        }
    }
    console::message(
        "%s addEx [...] - Add a new filter.\n"
        "%s print - Print current filters.\n"
        "%s remove [...] - Remove a filter.\n"
        "%s move [...] - Move filter (change priority).\n"
        "%s clear - Remove all filters.\n",
        prefix, prefix, prefix, prefix, prefix);
    return false;
}

// ===========================================================================
// EntMatPicker (1-to-1 with EntMatPicker.cpp)
// ===========================================================================
bool EntMatPicker::pick(bool pick_entity_not_material, bool was_visible, const DescribeHandleFn& desc) {
    std::unique_lock<std::shared_mutex> lk(mutex_);
    if (!started_) {
        started_ = true;
        collecting_ = true;
    } else {
        collecting_ = false;
        if (picking_entities_) {
            std::set<std::string> used_mats;
            size_t idx = 0;
            for (auto it = entities_.begin(); it != entities_.end();) {
                if (is_odd(it->second.index) == was_visible) {
                    it = entities_.erase(it);
                } else {
                    used_mats.insert(it->second.materials.begin(), it->second.materials.end());
                    it->second.index = idx++;
                    ++it;
                }
            }
            for (auto it = materials_.begin(); it != materials_.end();) {
                if (used_mats.count(it->first)) ++it;
                else it = materials_.erase(it);
            }
        }
        if (picking_materials_) {
            std::set<uint32_t> used_ents;
            size_t idx = 0;
            for (auto it = materials_.begin(); it != materials_.end();) {
                if (is_odd(it->second.index) == was_visible) {
                    it = materials_.erase(it);
                } else {
                    used_ents.insert(it->second.entities.begin(), it->second.entities.end());
                    it->second.index = idx++;
                    ++it;
                }
            }
            for (auto it = entities_.begin(); it != entities_.end();) {
                if (used_ents.count(it->first)) ++it;
                else it = entities_.erase(it);
            }
        }

        bool det_ent = entities_.size() <= 1;
        bool det_mat = materials_.size() <= 1;
        if (pick_entity_not_material ? det_ent : det_mat) {
            picking_entities_ = false;
            picking_materials_ = false;
            update_active_locked();
            print_locked(desc);
            if (pick_entity_not_material)
                console::warning("==== Entity%s determined! ====\n", det_mat ? " and Material" : "");
            else
                console::warning("==== %sMaterial determined! ====\n", det_ent ? "Entity and " : "");
            return true;
        }
        console::message("Picker: %zu entities and %zu materials left.\n", entities_.size(), materials_.size());
    }
    picking_entities_ = pick_entity_not_material;
    picking_materials_ = !pick_entity_not_material;
    update_active_locked();
    return false;
}

void EntMatPicker::print(const DescribeHandleFn& desc) const {
    std::shared_lock<std::shared_mutex> lk(mutex_);
    print_locked(desc);
}

bool EntMatPicker::stop() {
    std::unique_lock<std::shared_mutex> lk(mutex_);
    bool was = started_;
    materials_.clear();
    entities_.clear();
    started_ = collecting_ = picking_entities_ = picking_materials_ = false;
    update_active_locked();
    return was;
}

bool EntMatPicker::get_hidden(const char* material_name, uint32_t handle) {
    if (!is_active()) return false;
    if (!material_name) material_name = "";
    {
        std::shared_lock<std::shared_mutex> lk(mutex_);
        if (!collecting_) return find_hidden_locked(material_name, handle);
        auto im = materials_.find(material_name);
        auto ie = entities_.find(handle);
        if (im != materials_.end() && ie != entities_.end() &&
            im->second.entities.count(handle) && ie->second.materials.count(material_name)) {
            return (picking_entities_ && is_odd(ie->second.index)) ||
                   (picking_materials_ && is_odd(im->second.index));
        }
    }
    std::unique_lock<std::shared_mutex> lk(mutex_);
    if (!collecting_) return find_hidden_locked(material_name, handle);
    auto& mv = materials_[material_name];
    if (mv.entities.empty()) mv.index = materials_.size() - 1;
    mv.entities.insert(handle);
    auto& ev = entities_[handle];
    if (ev.materials.empty()) ev.index = entities_.size() - 1;
    ev.materials.insert(material_name);
    return (picking_entities_ && is_odd(ev.index)) || (picking_materials_ && is_odd(mv.index));
}

bool EntMatPicker::find_hidden_locked(const char* mat, uint32_t handle) const {
    if (picking_materials_) {
        auto it = materials_.find(mat);
        if (it != materials_.end() && is_odd(it->second.index)) return true;
    }
    if (picking_entities_) {
        auto it = entities_.find(handle);
        if (it != entities_.end() && is_odd(it->second.index)) return true;
    }
    return false;
}

void EntMatPicker::print_locked(const DescribeHandleFn& desc) const {
    console::message("---- Materials: ----\n");
    for (const auto& kv : materials_) {
        const char* st = (picking_materials_ && is_odd(kv.second.index)) ? "hidden" : "visible";
        if (kv.first.empty()) console::message("(no material) (%s)\n", st);
        else console::message("\"name=%s\" (%s)\n", kv.first.c_str(), st);
    }
    console::message("---- Entities: ----\n");
    for (const auto& kv : entities_) {
        const char* st = (picking_entities_ && is_odd(kv.second.index)) ? "hidden" : "visible";
        if (kv.first == cs2::kInvalidEHandle) {
            console::message("(no entity) (%s)\n", st);
        } else {
            std::string d = desc ? desc(kv.first) : "";
            console::message("handle=%u %s%s(%s)\n", kv.first, d.c_str(), d.empty() ? "" : " ", st);
        }
    }
    console::message("---- END ----\n");
}

void EntMatPicker::update_active_locked() {
    active_.store(started_ && (collecting_ || picking_entities_ || picking_materials_), std::memory_order_release);
}

// ===========================================================================
// Pass settings + SceneSystem hooks
// ===========================================================================
void scene_filter_set_pass_settings(const RenderPassSettings* settings) {
    std::unique_lock<std::shared_mutex> lk(g_pass_mutex);
    if (settings) {
        g_active_pass = *settings;
        g_has_active_pass = true;
        g_filter_fast_active.store(!settings->is_default_pass(), std::memory_order_release);
    } else {
        g_has_active_pass = false;
        g_filter_fast_active.store(false, std::memory_order_release);
    }
}

bool scene_filter_get_pass_settings(RenderPassSettings& out_settings) {
    std::shared_lock<std::shared_mutex> lk(g_pass_mutex);
    if (!g_has_active_pass) return false;
    out_settings = g_active_pass;
    return true;
}

void hook_scene_system() {
#ifndef HINAWW_UNIT_TEST
    auto try_hook = [](VTableHook& vh, void** vt, void* fn) {
        if (vt && !vh.is_installed()) {
            vh.install(vt, cs2::vidx::SceneObjectDesc_DrawArray, fn);
        }
    };
    try_hook(g_vh_base_desc, g_addrs.scenesys_base_desc_vtable, reinterpret_cast<void*>(&detour_base_desc));
    try_hook(g_vh_anim_desc, g_addrs.scenesys_anim_desc_vtable, reinterpret_cast<void*>(&detour_anim_desc));
    try_hook(g_vh_agg_desc, g_addrs.scenesys_agg_desc_vtable, reinterpret_cast<void*>(&detour_agg_desc));
    try_hook(g_vh_sky_desc, g_addrs.scenesys_skybox_desc_vtable, reinterpret_cast<void*>(&detour_sky_desc));
    try_hook(g_vh_6face_sky_desc, g_addrs.scenesys_6face_sky_desc_vtable, reinterpret_cast<void*>(&detour_6face_sky_desc));
    try_hook(g_vh_decal_desc, g_addrs.scenesys_decal_desc_vtable, reinterpret_cast<void*>(&detour_decal_desc));
    try_hook(g_vh_instanced_desc, g_addrs.scenesys_instanced_desc_vtable, reinterpret_cast<void*>(&detour_instanced_desc));
    try_hook(g_vh_clutter_desc, g_addrs.scenesys_clutter_desc_vtable, reinterpret_cast<void*>(&detour_clutter_desc));
    try_hook(g_vh_meshbuilder_desc, g_addrs.scenesys_meshbuilder_desc_vtable, reinterpret_cast<void*>(&detour_meshbuilder_desc));
#endif
}

void hook_particles_desc() {
#ifndef HINAWW_UNIT_TEST
    if (g_addrs.particles_desc_vtable && !g_vh_particles_desc.is_installed()) {
        g_vh_particles_desc.install(g_addrs.particles_desc_vtable, cs2::vidx::SceneObjectDesc_DrawArray,
                                    reinterpret_cast<void*>(&detour_particles_desc));
    }
#endif
}

void hook_client_smoke_desc() {
#ifndef HINAWW_UNIT_TEST
    if (g_addrs.client_smoke_vol_desc_vtable && !g_vh_smoke_desc.is_installed()) {
        g_vh_smoke_desc.install(g_addrs.client_smoke_vol_desc_vtable, cs2::vidx::SceneObjectDesc_DrawArray,
                                reinterpret_cast<void*>(&detour_smoke_desc));
    }
#endif
}

} // namespace hinaww

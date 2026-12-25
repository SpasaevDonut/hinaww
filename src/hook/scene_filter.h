#pragma once

#include "hook/console.h"
#include "hook/stream_settings.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <shared_mutex>
#include <string>

namespace hinaww {

enum class SceneActionFilterAction {
    Draw = 0,
    NoDraw = 1,
    ZOnly = 2,
};

struct SceneActionFilterQuery {
    std::optional<uint32_t> root_entity_handle;
    std::optional<uint32_t> parent_entity_handle;
    std::optional<uint32_t> entity_handle;
    std::optional<std::string> class_name;
    std::optional<std::string> model_name;
    std::optional<std::string> material_name;
    std::optional<std::string> view_name;
    std::optional<std::string> view_pass;
};

class SceneActionFilterList {
public:
    struct Entry {
        bool use_root_handle = false;
        bool use_parent_handle = false;
        bool use_handle = false;
        uint32_t root_handle = 0;
        uint32_t parent_handle = 0;
        uint32_t handle = 0;
        std::string class_name;
        std::string model_name;
        std::string material_name;
        std::string view_name;
        std::string view_pass;
        bool scope_pass = false;
        SceneActionFilterAction action = SceneActionFilterAction::Draw;

        bool matches(const SceneActionFilterQuery& q) const;
        bool matches_view(const SceneActionFilterQuery& q) const;
    };

    bool empty() const { return entries_.empty(); }
    void clear() { entries_.clear(); }
    void add(Entry e) { entries_.push_back(std::move(e)); }
    bool remove(int id);
    bool move(int id, int before_id);
    void print() const;

    bool match(const SceneActionFilterQuery& q, SceneActionFilterAction& out_action) const;
    bool match_pass(const SceneActionFilterQuery& q, SceneActionFilterAction& out_action) const;

    bool console(const CommandArgs& args);

    static const char* action_to_str(SceneActionFilterAction a);
    static bool try_parse_action(const char* s, SceneActionFilterAction& out);
    static bool parse_ex(const CommandArgs& args, Entry& out_entry);

private:
    std::list<Entry> entries_;
};

// 1-to-1 binary search entity/material picker (`mirv_streams picker`)
class EntMatPicker {
public:
    using DescribeHandleFn = std::function<std::string(uint32_t)>;

    bool pick(bool pick_entity_not_material, bool was_visible, const DescribeHandleFn& desc = nullptr);
    void print(const DescribeHandleFn& desc = nullptr) const;
    bool stop();
    bool is_active() const { return active_.load(std::memory_order_acquire); }
    bool get_hidden(const char* material_name, uint32_t handle);

private:
    struct MatVal {
        size_t index = 0;
        std::set<uint32_t> entities;
    };
    struct EntVal {
        size_t index = 0;
        std::set<std::string> materials;
    };

    static bool is_odd(size_t idx) { return (idx & 1) != 0; }
    bool find_hidden_locked(const char* mat, uint32_t handle) const;
    void print_locked(const DescribeHandleFn& desc) const;
    void update_active_locked();

    mutable std::shared_mutex mutex_;
    std::atomic<bool> active_{false};
    bool started_ = false;
    bool collecting_ = false;
    bool picking_entities_ = false;
    bool picking_materials_ = false;
    std::map<std::string, MatVal> materials_;
    std::map<uint32_t, EntVal> entities_;
};

// Global active scene filter state (per render pass) + picker
extern EntMatPicker g_ent_mat_picker;

void scene_filter_set_pass_settings(const RenderPassSettings* settings);
bool scene_filter_get_pass_settings(RenderPassSettings& out_settings);

// Install hooks in libscenesystem.so (and libparticles.so / libclient.so smoke desc)
void hook_scene_system();
void hook_particles_desc();
void hook_client_smoke_desc();

// Current render-thread draw block state (set by DrawArray hooks, read by Vulkan draw hooks)
struct SceneDrawBlockState {
    bool block_color = false;
    bool block_depth = false;
};
extern thread_local SceneDrawBlockState g_tls_draw_block;

} // namespace hinaww

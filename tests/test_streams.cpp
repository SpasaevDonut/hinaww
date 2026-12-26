#include "common/string_tools.h"
#include "hook/console.h"
#include "hook/cs2_sdk.h"
#include "hook/depth_shader_spv.h"
#include "hook/ffmpeg_stream.h"
#include "hook/image_output.h"
#include "hook/output_path.h"
#include "hook/rec_settings.h"
#include "hook/scene_filter.h"
#include "hook/vulkan_streams.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace hinaww {
cs2::EngineClientWrap g_engine_client;
}

using namespace hinaww;

namespace {

int g_failures = 0;

#define CHECK(cond, msg)                                                                   \
    do {                                                                                   \
        if (!(cond)) {                                                                     \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));         \
            ++g_failures;                                                                  \
        }                                                                                  \
    } while (0)

#define CHECK_NEAR(a, b, eps, msg)                                                         \
    do {                                                                                   \
        double _va = (a), _vb = (b);                                                       \
        if (std::fabs(_va - _vb) > (eps)) {                                                \
            std::fprintf(stderr, "FAIL [%s:%d]: %s (got %.6f, expected %.6f)\n",           \
                         __FILE__, __LINE__, (msg), _va, _vb);                             \
            ++g_failures;                                                                  \
        }                                                                                  \
    } while (0)

bool file_exists_local(const std::string& p) {
    struct stat st{};
    return stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

std::string make_temp_dir(const char* tag) {
    std::string p = std::string("/tmp/hinaww_test_") + tag + "_" + std::to_string(getpid());
    ensure_directories(p);
    return p;
}

void rm_rf(const std::string& p) {
    std::string cmd = "rm -rf \"" + p + "\"";
    (void)std::system(cmd.c_str());
}

void test_output_path_templates() {
    OutputPathValues v;
    v.set_string(OPV_RecordPath, "/tmp/captures");
    v.set_string(OPV_Take, "take");
    v.set_number(OPV_TakeNumber, 7);
    v.set_number(OPV_Tick, 1234);
    v.set_string(OPV_StreamName, "main");
    v.set_string(OPV_StreamPath, "/tmp/captures/take0007/main");
    v.set_string(OPV_SettingName, "afxFfmpegYuv420p");
    v.set_number(OPV_SequenceNr, 42);
    v.set_string(OPV_Ext, "tga");

    std::string out = v.expand("{RECORD_PATH}/{TAKE}{TAKE_NUMBER:4}/{STREAM_NAME}/{SEQUENCE_NR:5}.{EXT}");
    CHECK(out == "/tmp/captures/take0007/main/00042.tga", "OutputPathTemplate exact expansion");

    // Test take auto-increment directory scan
    std::string dir = make_temp_dir("takes");
    ensure_directories(dir + "/take0000");
    ensure_directories(dir + "/take0001");
    ensure_directories(dir + "/take0005");
    long long max_take = output_path_find_max_take_number(dir + "/take{TAKE_NUMBER:4}");
    CHECK(max_take == 5, "max existing take number is 5");
    rm_rf(dir);
}

void test_image_formats_tga_bmp_exr() {
    std::string dir = make_temp_dir("img");
    auto pool = std::make_shared<WorkerPool>(2);

    // 1. TGA (24-bit BGR)
    {
        OutImageSeqStream seq(OutImageSeqStream::Kind::TGA, dir + "/tga/{SEQUENCE_NR:5}.{EXT}", false, pool);
        auto img = std::make_shared<ImageBuffer>();
        img->allocate(ImageFormat::BGR, 16, 16);
        std::fill(img->data.begin(), img->data.end(), static_cast<uint8_t>(128));
        CHECK(seq.supply_frame(img), "write TGA frame");
        seq.close();
        CHECK(file_exists_local(dir + "/tga/00000.tga"), "TGA file created");
    }

    // 2. BMP (24-bit BGR)
    {
        OutImageSeqStream seq(OutImageSeqStream::Kind::BMP, dir + "/bmp/{SEQUENCE_NR:5}.{EXT}", false, pool);
        auto img = std::make_shared<ImageBuffer>();
        img->allocate(ImageFormat::BGR, 16, 16);
        std::fill(img->data.begin(), img->data.end(), static_cast<uint8_t>(64));
        CHECK(seq.supply_frame(img), "write BMP frame");
        seq.close();
        CHECK(file_exists_local(dir + "/bmp/00000.bmp"), "BMP file created");
    }

    // 3. OpenEXR ZIP compressed single-channel FLOAT Z
    {
        OutImageSeqStream seq(OutImageSeqStream::Kind::EXR_ZIP, dir + "/exr/{SEQUENCE_NR:5}.{EXT}", false, pool);
        auto img = std::make_shared<ImageBuffer>();
        img->allocate(ImageFormat::ZFloat, 32, 24);
        auto* fp = reinterpret_cast<float*>(img->data.data());
        for (int i = 0; i < 32 * 24; ++i) fp[i] = static_cast<float>(i) / 768.0f;
        CHECK(seq.supply_frame(img), "write EXR ZIP frame");
        seq.close();

        std::string exr_file = dir + "/exr/00000.exr";
        CHECK(file_exists_local(exr_file), "EXR file created");
        std::ifstream ifs(exr_file, std::ios::binary);
        uint32_t magic = 0;
        ifs.read(reinterpret_cast<char*>(&magic), 4);
        CHECK(magic == 20000630u, "valid OpenEXR magic header");
    }

    rm_rf(dir);
}

void test_depth_linearization() {
    StreamSettings st;
    st.capture_type = StreamCaptureType::DepthRgb;
    st.depth_mode = StreamDepthMode::PyramidalLinear;
    st.depth_channels = StreamDepthChannels::Gray;
    st.depth_val = 7.0f;
    st.depth_val_max = 1007.0f;

    // CS2 Source 2 uses normal-Z (0.0 = near, 1.0 = far):
    //   d = (-far*near / z + far) / (far - near)
    float near_z = 7.0f;
    float far_z = 28000.0f;
    float linear_d = 507.0f;
    float raw_d = (-far_z * near_z / linear_d + far_z) / (far_z - near_z);

    ImageBuffer out;
    linearize_depth_buffer(&raw_d, 1, 1, near_z, far_z, st, out);
    CHECK(out.desc.format == ImageFormat::BGRA, "DepthRgb gray -> BGRA");
    CHECK(out.data.size() == 4, "1 pixel BGRA");
    CHECK(std::abs(static_cast<int>(out.data[0]) - 128) <= 2, "linearized midpoint ~128");

    // Test HLAE CS2 default inverted depth range (depthVal=4096 -> depthValMax=0: near=white, far=black)
    st.depth_val = 4096.0f;
    st.depth_val_max = 0.0f;
    st.depth_channels = StreamDepthChannels::Gray;
    float z_near_obj = 1024.0f; // 25% of 4096 -> inverted output = 0.75 (~191)
    float raw_near_obj = (-far_z * near_z / z_near_obj + far_z) / (far_z - near_z);
    linearize_depth_buffer(&raw_near_obj, 1, 1, near_z, far_z, st, out);
    CHECK(std::abs(static_cast<int>(out.data[0]) - 191) <= 2, "inverted HLAE default range 4096->0 gives ~191 at z=1024");

    // Test viewport split [0.0, 0.95] with real CS2 near=4, far=10000
    float raw_vp = 0.95f * ((-10000.0f * 4.0f / 1024.0f + 10000.0f) / (10000.0f - 4.0f));
    linearize_depth_buffer(&raw_vp, 1, 1, 4.0f, 10000.0f, st, out, 0.0f, 0.95f);
    CHECK(std::abs(static_cast<int>(out.data[0]) - 191) <= 2, "viewport split [0, 0.95] unmaps accurately");

    // Test EXR float output mode (DepthFZIP writes real Hammer-unit linear depth = 507.0)
    st.depth_val = 7.0f;
    st.depth_val_max = 1007.0f;
    st.capture_type = StreamCaptureType::DepthFZIP;
    linearize_depth_buffer(&raw_d, 1, 1, near_z, far_z, st, out);
    CHECK(out.desc.format == ImageFormat::ZFloat, "DepthFZIP -> ZFloat");
    float zf = *reinterpret_cast<const float*>(out.data.data());
    CHECK_NEAR(zf, 507.0, 0.5, "DepthFZIP exact world-space linear depth ~507");

    // Test Depth24ZIP normalized [0, 1] EXR output mode
    st.capture_type = StreamCaptureType::Depth24ZIP;
    linearize_depth_buffer(&raw_d, 1, 1, near_z, far_z, st, out);
    CHECK(out.desc.format == ImageFormat::ZFloat, "Depth24ZIP -> ZFloat");
    float z24 = *reinterpret_cast<const float*>(out.data.data());
    CHECK_NEAR(z24, 0.5, 0.01, "Depth24ZIP normalized midpoint ~0.5");

    // Verify Dithered channel produces monochrome BGRA matching HLAE afx_depth_ps_5_0.acs grid
    st.capture_type = StreamCaptureType::DepthRgb;
    st.depth_mode = StreamDepthMode::PyramidalLinear;
    st.depth_channels = StreamDepthChannels::Dithered;
    st.depth_val = 4096.0f;
    st.depth_val_max = 0.0f;
    std::vector<float> flat_depth(16 * 16, raw_near_obj);
    linearize_depth_buffer(flat_depth.data(), 16, 16, near_z, far_z, st, out);
    bool mono_ok = true;
    for (size_t p = 0; p < 16 * 16; ++p) {
        if (out.data[p * 4 + 0] != out.data[p * 4 + 1] ||
            out.data[p * 4 + 1] != out.data[p * 4 + 2] ||
            out.data[p * 4 + 3] != 255) {
            mono_ok = false;
            break;
        }
    }
    CHECK(mono_ok, "Dithered depth outputs pure monochrome BGRA (R==G==B, A==255)");

    // Verify all precompiled SPIR-V 1.5 depth shader modules (1x, MSAA min-resolve, EXR R32F resolve)
    CHECK(vk_spv::kDepthPreviewVert[0] == 0x07230203u && vk_spv::kDepthPreviewVert[1] == 0x00010500u,
          "kDepthPreviewVert valid SPIR-V 1.5 header");
    CHECK(vk_spv::kDepthPreviewFrag[0] == 0x07230203u && vk_spv::kDepthPreviewFrag[1] == 0x00010500u,
          "kDepthPreviewFrag valid SPIR-V 1.5 header");
    CHECK(vk_spv::kDepthPreviewMsFrag[0] == 0x07230203u && vk_spv::kDepthPreviewMsFrag[1] == 0x00010500u,
          "kDepthPreviewMsFrag valid SPIR-V 1.5 header");
    CHECK(vk_spv::kDepthResolveMinMsFrag[0] == 0x07230203u && vk_spv::kDepthResolveMinMsFrag[1] == 0x00010500u,
          "kDepthResolveMinMsFrag valid SPIR-V 1.5 header");
}

void test_scene_filter_and_picker() {
    SceneActionFilterList fl;
    CHECK(fl.console(VecCommandArgs::from_line("actionFilter addEx className=C_CSPlayerPawn action=noDraw")),
          "addEx className");
    CHECK(fl.console(VecCommandArgs::from_line("actionFilter addEx name=\\*sky\\* action=zOnly")),
          "addEx material wildcard zOnly");

    SceneActionFilterQuery q1;
    q1.class_name = "C_CSPlayerPawn";
    SceneActionFilterAction act = SceneActionFilterAction::Draw;
    CHECK(fl.match(q1, act) && act == SceneActionFilterAction::NoDraw, "className rule matches");

    SceneActionFilterQuery q2;
    q2.material_name = "materials/skybox/de_dust2_sky.vmat";
    CHECK(fl.match(q2, act) && act == SceneActionFilterAction::ZOnly, "material wildcard rule matches");

    // Binary search EntMatPicker (returns false while narrowing, true once determined)
    EntMatPicker picker;
    CHECK(!picker.pick(false, false), "picker start collecting materials");
    CHECK(picker.is_active(), "picker active");
    picker.get_hidden("mat_a", 1);
    picker.get_hidden("mat_b", 2);
    picker.get_hidden("mat_c", 3);
    picker.get_hidden("mat_d", 4);
    CHECK(!picker.pick(false, true), "first binary-search step leaves 2 candidates");
    CHECK(picker.pick(false, true), "second binary-search step determines single material");
    CHECK(picker.stop(), "picker stop");
    CHECK(!picker.is_active(), "picker inactive after stop");
}

void test_mirv_streams_commands_and_presets() {
    std::string sink;
    console::set_test_sink(&sink);

    auto& mgr = RecordingSettingsManager::instance();
    CHECK(mgr.get_by_name("afxClassic") != nullptr, "afxClassic exists");
    CHECK(mgr.get_by_name("afxDefault") != nullptr, "afxDefault exists");
    CHECK(mgr.get_by_name("afxFfmpeg") != nullptr, "afxFfmpeg exists");
    CHECK(mgr.get_by_name("afxFfmpegYuv420p") != nullptr, "afxFfmpegYuv420p exists");
    CHECK(mgr.get_by_name("afxFfmpegLosslessBest") != nullptr, "afxFfmpegLosslessBest exists");
    CHECK(mgr.get_by_name("afxFfmpegProres4444") != nullptr, "afxFfmpegProres4444 exists");
    CHECK(mgr.get_by_name("afxSampler30") != nullptr, "afxSampler30 exists");

    // Dispatch real mirv_streams console commands (including all HLAE CS2 templates)
    CHECK(console::dispatch_local("mirv_streams add normal main"), "add normal main");
    CHECK(console::dispatch_local("mirv_streams add depth zpass"), "add depth zpass");
    CHECK(console::dispatch_local("mirv_streams add matteEntity players"), "add matteEntity players");
    CHECK(console::dispatch_local("mirv_streams add playersMatte plr"), "add playersMatte plr");
    CHECK(console::dispatch_local("mirv_streams add weaponsMatte wpn"), "add weaponsMatte wpn");
    CHECK(console::dispatch_local("mirv_streams add viewModelMatte vm"), "add viewModelMatte vm");
    CHECK(console::dispatch_local("mirv_streams add world wld"), "add world wld");
    CHECK(console::dispatch_local("mirv_streams add particlesBlack pb"), "add particlesBlack pb");
    CHECK(console::dispatch_local("mirv_streams add particlesWhite pw"), "add particlesWhite pw");
    CHECK(console::dispatch_local("mirv_streams edit main settings afxFfmpegYuv420p"), "edit main settings");
    CHECK(console::dispatch_local("mirv_streams edit zpass depthVal 4096"), "edit zpass depthVal");
    CHECK(console::dispatch_local("mirv_streams edit zpass depthValMax 0"), "edit zpass depthValMax");
    CHECK(console::dispatch_local("mirv_streams edit zpass depthChannels splitRgb"), "edit zpass depthChannels splitRgb");
    CHECK(console::dispatch_local("mirv_streams edit main capture beforePresent"), "edit main capture beforePresent");
    CHECK(console::dispatch_local("mirv_streams edit main captureType rgb"), "edit main captureType rgb");

    // Verify `mirv_streams edit main` prints ALL 27 settings cleanly on separate lines (no single >240 char line!)
    sink.clear();
    CHECK(console::dispatch_local("mirv_streams edit main"), "mirv_streams edit main prints help");
    size_t line_count = 0;
    size_t max_line_len = 0;
    {
        size_t pos = 0;
        while (pos < sink.size()) {
            size_t nl = sink.find('\n', pos);
            if (nl == std::string::npos) nl = sink.size();
            size_t len = nl - pos;
            if (len > 0) ++line_count;
            if (len > max_line_len) max_line_len = len;
            pos = nl + 1;
        }
    }
    CHECK(line_count == 27, "mirv_streams edit main prints all 27 settings on separate lines");
    CHECK(max_line_len < 200, "every mirv_streams edit help line is safely under CS2's 300-char console limit");
    CHECK(sink.find("mirv_streams edit main record [...]") != std::string::npos, "edit help lists record");
    CHECK(sink.find("mirv_streams edit main captureType [...]") != std::string::npos, "edit help lists captureType");
    CHECK(sink.find("mirv_streams edit main depthMode [...]") != std::string::npos, "edit help lists depthMode");
    CHECK(sink.find("mirv_streams edit main worldAction [...]") != std::string::npos, "edit help lists worldAction");
    CHECK(sink.find("mirv_streams edit main drawCampath [...]") != std::string::npos, "edit help lists drawCampath");

    // Verify Current value output for queried options
    for (const char* q : {"capture", "captureType", "depthMode", "depthChannels", "clear", "clearBeforeUI"}) {
        sink.clear();
        CHECK(console::dispatch_local(std::string("mirv_streams edit main ") + q), "query stream option");
        CHECK(sink.find("Current value:") != std::string::npos, "queried option prints Current value");
    }

    // Verify native autosuggest tree for mirv_streams & mirv_campath & top-level mirv_
    {
        auto has = [](const std::vector<std::string>& v, const std::string& target) {
            for (const auto& s : v) {
                if (s == target) return true;
            }
            return false;
        };

        auto top = console::complete_local("mirv_");
        CHECK(has(top, "mirv_streams"), "top-level mirv_ suggests mirv_streams");
        CHECK(has(top, "mirv_campath"), "top-level mirv_ suggests mirv_campath");

        auto s_sub = console::complete_local("mirv_streams ");
        CHECK(has(s_sub, "mirv_streams add"), "mirv_streams suggests add");
        CHECK(has(s_sub, "mirv_streams edit"), "mirv_streams suggests edit");
        CHECK(has(s_sub, "mirv_streams record"), "mirv_streams suggests record");
        CHECK(has(s_sub, "mirv_streams settings"), "mirv_streams suggests settings");

        auto s_edit_stream = console::complete_local("mirv_streams edit ");
        CHECK(has(s_edit_stream, "mirv_streams edit main"), "mirv_streams edit suggests dynamic stream main");
        CHECK(has(s_edit_stream, "mirv_streams edit zpass"), "mirv_streams edit suggests dynamic stream zpass");

        auto s_edit_opts = console::complete_local("mirv_streams edit main ");
        CHECK(s_edit_opts.size() == 27, "mirv_streams edit main suggests all 27 options");
        CHECK(has(s_edit_opts, "mirv_streams edit main depthVal"), "edit main suggests depthVal");
        CHECK(has(s_edit_opts, "mirv_streams edit main worldAction"), "edit main suggests worldAction");

        auto s_edit_dep = console::complete_local("mirv_streams edit main dep");
        CHECK(s_edit_dep.size() == 5, "mirv_streams edit main dep filters to 5 depth* options");
        CHECK(has(s_edit_dep, "mirv_streams edit main depthMode"), "dep suggests depthMode");
        CHECK(has(s_edit_dep, "mirv_streams edit main depthChannels"), "dep suggests depthChannels");

        auto s_edit_dm = console::complete_local("mirv_streams edit main depthMode ");
        CHECK(has(s_edit_dm, "mirv_streams edit main depthMode pyramidalLinear"), "depthMode suggests pyramidalLinear");

        auto s_edit_dc = console::complete_local("mirv_streams edit main depthChannels ");
        CHECK(has(s_edit_dc, "mirv_streams edit main depthChannels splitRgb"), "depthChannels suggests splitRgb");

        auto s_edit_set = console::complete_local("mirv_streams edit main settings afxFf");
        CHECK(has(s_edit_set, "mirv_streams edit main settings afxFfmpeg"), "settings suggests afxFfmpeg");
        CHECK(has(s_edit_set, "mirv_streams edit main settings afxFfmpegYuv420p"), "settings suggests afxFfmpegYuv420p");

        auto s_edit_act = console::complete_local("mirv_streams edit main worldAction ");
        CHECK(has(s_edit_act, "mirv_streams edit main worldAction draw"), "worldAction suggests draw");
        CHECK(has(s_edit_act, "mirv_streams edit main worldAction noDraw"), "worldAction suggests noDraw");
        CHECK(has(s_edit_act, "mirv_streams edit main worldAction zOnly"), "worldAction suggests zOnly");

        auto s_edit_af = console::complete_local("mirv_streams edit main actionFilter addEx ");
        CHECK(has(s_edit_af, "mirv_streams edit main actionFilter addEx action=noDraw"), "actionFilter addEx suggests action=noDraw");

        auto s_edit_af2 = console::complete_local("mirv_streams edit main actionFilter addEx action=noDraw ");
        CHECK(!has(s_edit_af2, "mirv_streams edit main actionFilter addEx action=noDraw action=draw"),
              "actionFilter addEx omits action= after action= is already given");
        CHECK(has(s_edit_af2, "mirv_streams edit main actionFilter addEx action=noDraw scope=pass"),
              "actionFilter addEx still suggests scope=pass");

        // Leading whitespace, quoted spaced names, unclosed quotes, and empty quotes
        auto lead_top = console::complete_local("  mirv_");
        CHECK(has(lead_top, "mirv_streams"), "leading whitespace still completes top-level mirv_streams");
        auto lead_sub = console::complete_local("  mirv_streams ");
        CHECK(has(lead_sub, "mirv_streams edit"), "leading whitespace completes mirv_streams subcommands");

        CHECK(console::dispatch_local("mirv_streams add normal \"my stream\""), "add spaced stream");
        auto q_unclosed = console::complete_local("mirv_streams edit \"my ");
        CHECK(has(q_unclosed, "mirv_streams edit \"my stream\""),
              "unclosed quote with trailing space stays on stream name argument");
        auto q_closed_sp = console::complete_local("mirv_streams edit \"my stream\" ");
        CHECK(has(q_closed_sp, "mirv_streams edit \"my stream\" depthVal"),
              "closed quote followed by space advances to stream option argument");
        auto q_empty = console::complete_local("mirv_streams edit \"\" ");
        CHECK(has(q_empty, "mirv_streams edit \"\" record"),
              "empty quoted argument is preserved as \"\" in cmd_prefix");
        CHECK(console::dispatch_local("mirv_streams remove \"my stream\""), "remove spaced stream");

        // Protected vs custom settings remove & settings edit option validation
        auto s_rem_none = console::complete_local("mirv_streams settings remove ");
        CHECK(!has(s_rem_none, "mirv_streams settings remove afxFfmpeg"),
              "settings remove never suggests protected built-in presets");
        CHECK(console::dispatch_local("mirv_streams settings add sampler mySampler"), "add custom sampler setting");
        auto s_rem_custom = console::complete_local("mirv_streams settings remove ");
        CHECK(has(s_rem_custom, "mirv_streams settings remove mySampler"),
              "settings remove suggests non-protected custom setting");
        auto s_bad_opt = console::complete_local("mirv_streams settings edit afxFfmpeg format ");
        CHECK(s_bad_opt.empty(), "settings edit does not suggest format values for ffmpeg presets");
        auto s_good_opt = console::complete_local("mirv_streams settings edit afxClassic format ");
        CHECK(has(s_good_opt, "mirv_streams settings edit afxClassic format tga"),
              "settings edit suggests format values for afxClassic");
        CHECK(console::dispatch_local("mirv_streams settings remove mySampler"), "cleanup custom sampler setting");

        auto cp_interp = console::complete_local("mirv_campath edit interp rotation ");
        CHECK(has(cp_interp, "mirv_campath edit interp rotation sCubic"), "mirv_campath edit interp rotation suggests sCubic");

        // Campath dynamic keyframe index / anchor / select completion
        g_campath.clear();
        g_campath.add(1.0, CamPathValue(0, 0, 0, 0, 0, 0, 90));
        g_campath.add(2.0, CamPathValue(10, 0, 0, 0, 0, 0, 90));
        auto cp_rm = console::complete_local("mirv_campath remove ");
        CHECK(has(cp_rm, "mirv_campath remove 0") && has(cp_rm, "mirv_campath remove 1"),
              "mirv_campath remove suggests valid keyframe indices");
        auto cp_anc = console::complete_local("mirv_campath edit anchor ");
        CHECK(has(cp_anc, "mirv_campath edit anchor #0") && has(cp_anc, "mirv_campath edit anchor #1"),
              "mirv_campath edit anchor suggests #id");
        auto cp_anc_dst = console::complete_local("mirv_campath edit anchor #0 ");
        CHECK(has(cp_anc_dst, "mirv_campath edit anchor #0 current"),
              "mirv_campath edit anchor #0 suggests current");
        auto cp_sel2 = console::complete_local("mirv_campath select current ");
        CHECK(has(cp_sel2, "mirv_campath select current current"),
              "mirv_campath select suggests second current endpoint");
        g_campath.clear();

        auto camio_sub = console::complete_local("mirv_camio export ");
        CHECK(has(camio_sub, "mirv_camio export start") && has(camio_sub, "mirv_camio export end"),
              "mirv_camio export suggests start/end");
        auto fov_sc = console::complete_local("mirv_fov_scaling ");
        CHECK(has(fov_sc, "mirv_fov_scaling alienSwarm"), "mirv_fov_scaling suggests alienSwarm");
        auto tm_mode = console::complete_local("mirv_time mode ");
        CHECK(has(tm_mode, "mirv_time mode resumePaused"), "mirv_time mode suggests resumePaused");
    }

    // Verify Source 2 CUtlVectorStr ABI growth, fixed-growable transition, external clamp, and signedness flags
    {
        struct MockTier0State {
            int alloc_calls = 0;
            int realloc_calls = 0;
            int free_calls = 0;
            bool realloc_on_inline = false;
            void* inline_ptr = nullptr;
        };
        static MockTier0State s_mock;
        s_mock = MockTier0State{};

        console::Tier0AllocTestHooks hooks{};
        hooks.alloc_fn = [](size_t sz) -> void* {
            ++s_mock.alloc_calls;
            return std::malloc(sz);
        };
        hooks.realloc_fn = [](void* p, size_t sz) -> void* {
            ++s_mock.realloc_calls;
            if (p == s_mock.inline_ptr) s_mock.realloc_on_inline = true;
            return std::realloc(p, sz);
        };
        hooks.free_fn = [](void* p) {
            ++s_mock.free_calls;
            std::free(p);
        };
        hooks.utlstr_set_fn = [](cs2::CUtlString* s, const char* txt) {
            if (s->m_pString) std::free(s->m_pString);
            s->m_pString = txt ? strdup(txt) : nullptr;
        };
        console::set_tier0_test_hooks(&hooks);

        auto free_vec = [](cs2::CUtlVectorStr& v) {
            for (int32_t i = 0; i < v.m_Size && v.m_pMemory; ++i) {
                std::free(v.m_pMemory[i].m_pString);
                v.m_pMemory[i].m_pString = nullptr;
            }
            if (v.m_pMemory && !v.is_external_memory()) {
                std::free(v.m_pMemory);
                v.m_pMemory = nullptr;
            }
        };

        // 1. Flag classification (must handle 0x80000000 and -1 as external, NOT heap!)
        cs2::CUtlVectorStr flag_v{};
        flag_v.m_nGrowSize = 0;
        CHECK(!flag_v.is_external_memory(), "m_nGrowSize=0 is heap-owned");
        flag_v.m_nGrowSize = static_cast<int32_t>(0x80000000u);
        CHECK(flag_v.is_external_memory() && flag_v.is_fixed_growable() && !flag_v.is_non_growable_external(),
              "m_nGrowSize=0x80000000 is external fixed-growable");
        flag_v.m_nGrowSize = -1;
        CHECK(flag_v.is_external_memory() && flag_v.is_non_growable_external(),
              "m_nGrowSize=-1 is non-growable external");
        flag_v.m_nGrowSize = 0x40000000;
        CHECK(flag_v.is_external_memory() && flag_v.is_non_growable_external(),
              "m_nGrowSize=0x40000000 is non-growable external");

        // 2. Normal empty heap vector growth + 64-item cap
        cs2::CUtlVectorStr heap_v{};
        std::vector<std::string> many;
        for (int i = 0; i < 80; ++i) many.push_back("opt_" + std::to_string(i));
        console::push_s2_suggestions_for_test(&heap_v, many);
        CHECK(heap_v.m_Size == 64, "push_s2_suggestions caps at 64 entries");
        CHECK(heap_v.m_pMemory != nullptr && std::strcmp(heap_v.m_pMemory[0].m_pString, "opt_0") == 0 &&
              std::strcmp(heap_v.m_pMemory[63].m_pString, "opt_63") == 0,
              "heap vector populated accurately");
        free_vec(heap_v);

        // 3. CUtlVectorFixedGrowable inline stack buffer overflowing to heap (NEVER reallocs inline!)
        cs2::CUtlString inline_buf[2]{};
        inline_buf[0].m_pString = strdup("preexisting");
        s_mock.inline_ptr = inline_buf;
        s_mock.realloc_calls = 0;
        s_mock.realloc_on_inline = false;

        cs2::CUtlVectorStr fixed_v{};
        fixed_v.m_Size = 1;
        fixed_v.m_pMemory = inline_buf;
        fixed_v.m_nAllocationCount = 2;
        fixed_v.m_nGrowSize = static_cast<int32_t>(0x80000000u);
        console::push_s2_suggestions_for_test(&fixed_v, {"a", "b", "c", "d"});
        CHECK(!s_mock.realloc_on_inline && s_mock.realloc_calls == 0,
              "fixed-growable transition allocates fresh heap memory instead of reallocating inline buffer");
        CHECK(!fixed_v.is_external_memory(), "fixed-growable clears external bit after transitioning to heap");
        CHECK(fixed_v.m_pMemory != inline_buf && fixed_v.m_Size == 5,
              "fixed-growable preserves existing item and appends new items");
        CHECK(std::strcmp(fixed_v.m_pMemory[0].m_pString, "preexisting") == 0 &&
              std::strcmp(fixed_v.m_pMemory[4].m_pString, "d") == 0,
              "fixed-growable contents intact after heap migration");
        free_vec(fixed_v);

        // 4. External non-growable buffer (-1): clamps at capacity without alloc/realloc
        cs2::CUtlString ext_buf[2]{};
        s_mock.alloc_calls = 0;
        s_mock.realloc_calls = 0;
        cs2::CUtlVectorStr ext_v{};
        ext_v.m_Size = 0;
        ext_v.m_pMemory = ext_buf;
        ext_v.m_nAllocationCount = 2;
        ext_v.m_nGrowSize = -1;
        console::push_s2_suggestions_for_test(&ext_v, {"x", "y", "z"});
        CHECK(s_mock.alloc_calls == 0 && s_mock.realloc_calls == 0,
              "non-growable external buffer never calls alloc/realloc");
        CHECK(ext_v.m_Size == 2 && std::strcmp(ext_buf[0].m_pString, "x") == 0 &&
              std::strcmp(ext_buf[1].m_pString, "y") == 0,
              "non-growable external buffer clamps safely at capacity");
        free_vec(ext_v);

        // 5. Negative m_Size defensive guard
        cs2::CUtlVectorStr neg_v{};
        neg_v.m_Size = -3;
        console::push_s2_suggestions_for_test(&neg_v, {"bad"});
        CHECK(neg_v.m_Size == -3 && neg_v.m_pMemory == nullptr, "negative m_Size safely ignored");

        console::set_tier0_test_hooks(nullptr);
    }

    // Verify SceneSystem shadow atlas console spam filter (default ON)
    CHECK(console::shadow_atlas_spam_filter_enabled(), "shadowAtlasSpam filter enabled by default");
    CHECK(console::is_shadow_atlas_spam_message(
              "Light %p: failed to allocate %ix%i shadow %s from atlas (%i failed this frame, freed %i lru rects)\n"),
          "suppresses Light shadow atlas spam format string");
    CHECK(console::is_shadow_atlas_spam_message(
              "Cached Light %p (%s): failed to allocate %ix%i shadow from atlas (%i failed this frame, freed %i lru rects)\n"),
          "suppresses Cached Light shadow atlas spam");
    CHECK(console::is_shadow_atlas_spam_message(
              "View %s: failed to allocate %ix%i CSM %i for %s -- %s\n"),
          "suppresses View CSM shadow atlas spam");
    CHECK(console::is_shadow_atlas_spam_message(
              "Too many cached shadows needed per frame, maximum is %i, failed to allocate %i this frame\n"),
          "suppresses Too many cached shadows spam");
    CHECK(console::is_shadow_atlas_spam_message(
              "[SceneSystem] Light 0x7f31b1cd08b0: failed to allocate 1792x1792 shadow Player 0 - Mixed Shadow 0 from atlas (1 failed this frame, freed 0 lru rects)\n"),
          "suppresses formatted SceneSystem shadow atlas spam");
    CHECK(!console::is_shadow_atlas_spam_message("Loaded map de_dust2\n"), "does not suppress normal logs");
    CHECK(!console::is_shadow_atlas_spam_message("Light 0x1234 created ok\n"), "does not suppress non-error light logs");
    CHECK(!console::is_shadow_atlas_spam_message("Failed to allocate GPU buffer\n"), "does not suppress unrelated allocation errors");
    console::set_shadow_atlas_spam_filter(false);
    CHECK(!console::shadow_atlas_spam_filter_enabled(), "shadowAtlasSpam filter can be disabled");
    console::set_shadow_atlas_spam_filter(true);
    CHECK(console::shadow_atlas_spam_filter_enabled(), "shadowAtlasSpam filter can be re-enabled");

    CHECK(console::dispatch_local("mirv_streams record fps 60"), "record fps 60");
    CHECK(console::dispatch_local("mirv_streams record campath enabled 1"), "record campath enabled 1");
    CHECK(StreamsManager::instance().campath_autosave(), "record campath enabled state updated");
    CHECK(console::dispatch_local("mirv_streams record cam enabled 1"), "record cam enabled 1");
    CHECK(StreamsManager::instance().cam_export(), "record cam enabled state updated");
    CHECK(console::dispatch_local("mirv_streams record take clip"), "record take clip");

    sink.clear();
    CHECK(console::dispatch_local("mirv_streams print"), "mirv_streams print");
    CHECK(sink.find("main") != std::string::npos, "print lists main");
    CHECK(sink.find("zpass") != std::string::npos, "print lists zpass");
    CHECK(sink.find("players") != std::string::npos, "print lists players");
    CHECK(sink.find("plr") != std::string::npos, "print lists plr");
    CHECK(sink.find("wpn") != std::string::npos, "print lists wpn");
    CHECK(sink.find("vm") != std::string::npos, "print lists vm");
    CHECK(sink.find("wld") != std::string::npos, "print lists wld");

    for (const char* rm : {"main", "zpass", "players", "plr", "wpn", "vm", "wld", "pb", "pw"}) {
        CHECK(console::dispatch_local(std::string("mirv_streams remove ") + rm), "remove stream");
    }
    console::set_test_sink(nullptr);
}

void test_live_system_ffmpeg_encoding() {
    std::string ffmpeg = default_system_ffmpeg_path();
    CHECK(!ffmpeg.empty(), "system ffmpeg detected");
    if (ffmpeg.empty()) return;

    std::string dir = make_temp_dir("ffmpeg");
    auto setting = RecordingSettingsManager::instance().get_by_name("afxFfmpegYuv420p");
    CHECK(setting != nullptr, "afxFfmpegYuv420p preset found");

    OutputPathValues pv;
    pv.set_string(OPV_RecordPath, dir);
    pv.set_string(OPV_Take, "take");
    pv.set_number(OPV_TakeNumber, 0);
    pv.set_string(OPV_StreamName, "main");
    pv.set_string(OPV_StreamPath, dir);
    pv.set_string(OPV_SettingName, "afxFfmpegYuv420p");

    // Feed 15 synthetic 160x90 BGR frames through the real system ffmpeg pipe!
    auto stream = setting->create_stream(pv, 30.0, std::make_shared<WorkerPool>(1));
    CHECK(stream != nullptr, "OutFfmpegStream created");

    for (int f = 0; f < 15; ++f) {
        auto img = std::make_shared<ImageBuffer>();
        img->allocate(ImageFormat::BGR, 160, 90);
        for (int y = 0; y < 90; ++y) {
            for (int x = 0; x < 160; ++x) {
                size_t idx = static_cast<size_t>((y * 160 + x) * 3);
                img->data[idx + 0] = static_cast<uint8_t>((x + f * 12) & 0xFF);
                img->data[idx + 1] = static_cast<uint8_t>((y * 2) & 0xFF);
                img->data[idx + 2] = static_cast<uint8_t>((f * 16) & 0xFF);
            }
        }
        CHECK(stream->supply_frame(img), "supply frame to system ffmpeg");
    }
    stream->close();
    stream.reset();

    std::string mp4 = dir + "/video.mp4";
    CHECK(file_exists_local(mp4), "system ffmpeg produced video.mp4");
    struct stat st{};
    CHECK(stat(mp4.c_str(), &st) == 0 && st.st_size > 500, "video.mp4 is non-empty valid file");
    std::printf("  [FFmpeg live pipe] %s -> %lld bytes (encoded with %s)\n",
                mp4.c_str(), static_cast<long long>(st.st_size), ffmpeg.c_str());

    // Verify concurrent async FFmpeg writers with begin_close() / close() parallel shutdown.
    std::string dir_a = dir + "/par_a";
    std::string dir_b = dir + "/par_b";
    OutputPathValues pv_a = pv;
    pv_a.set_string(OPV_StreamPath, dir_a);
    OutputPathValues pv_b = pv;
    pv_b.set_string(OPV_StreamPath, dir_b);
    auto stream_a = setting->create_stream(pv_a, 30.0, nullptr);
    auto stream_b = setting->create_stream(pv_b, 30.0, nullptr);
    CHECK(stream_a && stream_b, "parallel OutFfmpegStream pair created");
    for (int f = 0; f < 10; ++f) {
        auto img = std::make_shared<ImageBuffer>();
        img->allocate(ImageFormat::BGRA, 160, 90);
        std::fill(img->data.begin(), img->data.end(), static_cast<uint8_t>((f * 20) & 0xFF));
        CHECK(stream_a->supply_frame(img), "supply frame to parallel stream A");
        CHECK(stream_b->supply_frame(img), "supply frame to parallel stream B");
    }
    stream_a->begin_close();
    stream_b->begin_close();
    stream_a->close();
    stream_b->close();
    CHECK(file_exists_local(dir_a + "/video.mp4") && file_exists_local(dir_b + "/video.mp4"),
          "parallel system ffmpeg streams produced both video.mp4 files");

    rm_rf(dir);
}

} // namespace

int main() {
    test_output_path_templates();
    test_image_formats_tga_bmp_exr();
    test_depth_linearization();
    test_scene_filter_and_picker();
    test_mirv_streams_commands_and_presets();
    test_live_system_ffmpeg_encoding();

    if (g_failures == 0) {
        std::printf("ALL STREAMS, EXR, DEPTH & LIVE FFMPEG TESTS PASSED\n");
        return 0;
    }
    std::fprintf(stderr, "%d FAILURE(S)\n", g_failures);
    return 1;
}

#include "hook/rec_settings.h"
#include "hook/ffmpeg_stream.h"
#include "common/string_tools.h"

#include <algorithm>
#include <cstdlib>

namespace hinaww {

namespace {

constexpr unsigned kClassicPathAllowed =
    OPV_RecordPath | OPV_Take | OPV_TakeNumber | OPV_Tick | OPV_Time |
    OPV_StreamName | OPV_StreamPath | OPV_SettingName | OPV_SequenceNr | OPV_Ext;

constexpr unsigned kFfmpegPathAllowed =
    OPV_RecordPath | OPV_Take | OPV_TakeNumber | OPV_Tick | OPV_Time |
    OPV_StreamName | OPV_StreamPath | OPV_SettingName;

// 1. afxClassic — image sequence (TGA / BMP / EXR)
class ClassicSetting : public RecordingSetting {
public:
    ClassicSetting()
        : RecordingSetting("afxClassic", true),
          path_("{STREAM_PATH}/{SEQUENCE_NR}.{EXT}", kClassicPathAllowed, OPV_SequenceNr) {}

    std::shared_ptr<OutVideoStream> create_stream(
        const OutputPathValues& pv, double /*fps*/, const std::shared_ptr<WorkerPool>& pool) override {
        OutputPathValues v = pv;
        v.set_string(OPV_SettingName, name_);
        std::string expanded = v.expand(path_.get(), OPV_SequenceNr | OPV_Ext);
        auto kind = use_bmp_ ? OutImageSeqStream::Kind::BMP : OutImageSeqStream::Kind::TGA;
        return std::make_shared<OutImageSeqStream>(kind, expanded, true, pool);
    }

    void console_edit(const CommandArgs& args) override {
        int argc = args.argc();
        const char* arg0 = args.argv(0);
        if (argc >= 2) {
            const char* arg1 = args.argv(1);
            if (iequals(arg1, "format")) {
                if (argc >= 3) {
                    if (iequals(args.argv(2), "bmp")) { use_bmp_ = true; return; }
                    if (iequals(args.argv(2), "tga")) { use_bmp_ = false; return; }
                }
                console::message("%s format bmp|tga\nCurrent value: %s\n", arg0, use_bmp_ ? "bmp" : "tga");
                return;
            } else if (iequals(arg1, "path")) {
                SubCommandArgs sub(args, 2);
                path_.console(sub, "Image output path template.");
                return;
            }
        }
        console::message(
            "%s format bmp|tga (current: %s)\n"
            "%s path [...] (current: \"%s\")\n",
            arg0, use_bmp_ ? "bmp" : "tga",
            arg0, path_.get().c_str());
    }

    std::vector<std::string> edit_subcommands() const override {
        return {"format", "path"};
    }

private:
    bool use_bmp_ = false;
    OutputPathSetting path_;
};

// 2. afxDefault — indirection wrapper pointing to another setting (defaults to afxClassic)
class DefaultSetting : public RecordingSetting {
public:
    explicit DefaultSetting(std::shared_ptr<RecordingSetting> target)
        : RecordingSetting("afxDefault", true), target_(std::move(target)) {}

    std::shared_ptr<OutVideoStream> create_stream(
        const OutputPathValues& pv, double fps, const std::shared_ptr<WorkerPool>& pool) override {
        return target_ ? target_->create_stream(pv, fps, pool) : nullptr;
    }

    void console_edit(const CommandArgs& args) override {
        int argc = args.argc();
        const char* arg0 = args.argv(0);
        if (argc >= 2 && iequals(args.argv(1), "settings")) {
            if (argc >= 3) {
                auto s = RecordingSettingsManager::instance().get_by_name(args.argv(2));
                if (!s) {
                    console::warning("AFXERROR: There is no recording setting named %s.\n", args.argv(2));
                    return;
                }
                if (s.get() == this) {
                    console::warning("AFXERROR: Circular reference not allowed.\n");
                    return;
                }
                target_ = std::move(s);
                return;
            }
        }
        console::message("%s settings <settingName>\nCurrent value: %s\n",
                         arg0, target_ ? target_->name().c_str() : "(none)");
    }

    std::vector<std::string> edit_subcommands() const override {
        return {"settings"};
    }

private:
    std::shared_ptr<RecordingSetting> target_;
};

// 3. ffmpeg / ffmpegEx — pipes raw frames directly to system ffmpeg
class FfmpegSetting : public RecordingSetting {
public:
    FfmpegSetting(std::string name, bool is_protected, std::string options,
                  std::string default_path = "{STREAM_PATH}/video.mp4", bool is_ex = false)
        : RecordingSetting(std::move(name), is_protected),
          options_(std::move(options)),
          path_(default_path.c_str(), kFfmpegPathAllowed),
          is_ex_(is_ex) {}

    std::shared_ptr<OutVideoStream> create_stream(
        const OutputPathValues& pv, double fps, const std::shared_ptr<WorkerPool>& /*pool*/) override {
        OutputPathValues v = pv;
        v.set_string(OPV_SettingName, name_);
        std::string out_file = v.expand(path_.get());
        std::string stream_dir = parent_directory(out_file);
        return std::make_shared<OutFfmpegStream>(
            out_file, stream_dir, options_, fps, custom_ffmpeg_path_, is_ex_);
    }

    void console_edit(const CommandArgs& args) override {
        int argc = args.argc();
        const char* arg0 = args.argv(0);
        if (argc >= 2) {
            const char* arg1 = args.argv(1);
            if (iequals(arg1, "options")) {
                if (argc >= 3) {
                    if (protected_) {
                        console::warning("AFXERROR: Setting %s is protected and can not be edited.\n", name_.c_str());
                        return;
                    }
                    options_ = args.argv(2);
                    return;
                }
                console::message("%s options \"<options>\"\nCurrent value: %s\n", arg0, options_.c_str());
                return;
            } else if (iequals(arg1, "path")) {
                if (argc >= 3 && protected_) {
                    console::warning("AFXERROR: Setting %s is protected and can not be edited.\n", name_.c_str());
                    return;
                }
                SubCommandArgs sub(args, 2);
                path_.console(sub, "FFmpeg output file path template.");
                return;
            } else if (iequals(arg1, "ffmpegPath")) {
                if (argc >= 3) {
                    if (iequals(args.argv(2), "default")) custom_ffmpeg_path_.clear();
                    else custom_ffmpeg_path_ = args.argv(2);
                    return;
                }
                console::message("%s ffmpegPath default|\"<path>\"\nCurrent value: %s\n",
                                 arg0, custom_ffmpeg_path_.empty() ? default_system_ffmpeg_path().c_str() : custom_ffmpeg_path_.c_str());
                return;
            }
        }
        console::message(
            "%s options [...] (current: %s)\n"
            "%s path [...] (current: \"%s\")\n"
            "%s ffmpegPath [...] (current: %s)\n",
            arg0, options_.c_str(),
            arg0, path_.get().c_str(),
            arg0, custom_ffmpeg_path_.empty() ? default_system_ffmpeg_path().c_str() : custom_ffmpeg_path_.c_str());
    }

    std::vector<std::string> edit_subcommands() const override {
        return {"options", "path", "ffmpegPath"};
    }

private:
    std::string options_;
    OutputPathSetting path_;
    std::string custom_ffmpeg_path_;
    bool is_ex_ = false;
};

// 4. sampler — EasySampler temporal supersampling wrapper
class SamplerSetting : public RecordingSetting {
public:
    SamplerSetting(std::string name, bool is_protected, std::shared_ptr<RecordingSetting> target,
                   OutSamplerStream::Method method, double out_fps, double exposure, double strength)
        : RecordingSetting(std::move(name), is_protected),
          target_(std::move(target)), method_(method),
          out_fps_(out_fps), exposure_(exposure), strength_(strength) {}

    std::shared_ptr<OutVideoStream> create_stream(
        const OutputPathValues& pv, double in_fps, const std::shared_ptr<WorkerPool>& pool) override {
        if (!target_) return nullptr;
        auto child = target_->create_stream(pv, out_fps_, pool);
        if (!child) return nullptr;
        return std::make_shared<OutSamplerStream>(child, in_fps, out_fps_, method_, exposure_, strength_);
    }

    void console_edit(const CommandArgs& args) override {
        int argc = args.argc();
        const char* arg0 = args.argv(0);
        if (argc >= 2) {
            const char* arg1 = args.argv(1);
            if (iequals(arg1, "settings")) {
                if (argc >= 3) {
                    if (protected_) { console::warning("AFXERROR: Protected setting.\n"); return; }
                    auto s = RecordingSettingsManager::instance().get_by_name(args.argv(2));
                    if (!s || s.get() == this) { console::warning("AFXERROR: Invalid setting %s.\n", args.argv(2)); return; }
                    target_ = std::move(s);
                    return;
                }
                console::message("%s settings <name>\nCurrent value: %s\n", arg0, target_ ? target_->name().c_str() : "(none)");
                return;
            } else if (iequals(arg1, "fps")) {
                if (argc >= 3 && !protected_) { out_fps_ = std::atof(args.argv(2)); return; }
                console::message("%s fps <f>\nCurrent value: %f\n", arg0, out_fps_);
                return;
            } else if (iequals(arg1, "method")) {
                if (argc >= 3 && !protected_) {
                    if (iequals(args.argv(2), "rectangle")) { method_ = OutSamplerStream::Method::Rectangle; return; }
                    if (iequals(args.argv(2), "trapezoid")) { method_ = OutSamplerStream::Method::Trapezoid; return; }
                }
                console::message("%s method rectangle|trapezoid\nCurrent value: %s\n",
                                 arg0, method_ == OutSamplerStream::Method::Rectangle ? "rectangle" : "trapezoid");
                return;
            } else if (iequals(arg1, "exposure")) {
                if (argc >= 3 && !protected_) { exposure_ = std::atof(args.argv(2)); return; }
                console::message("%s exposure <0..1>\nCurrent value: %f\n", arg0, exposure_);
                return;
            } else if (iequals(arg1, "strength")) {
                if (argc >= 3 && !protected_) { strength_ = std::atof(args.argv(2)); return; }
                console::message("%s strength <0..1>\nCurrent value: %f\n", arg0, strength_);
                return;
            }
        }
        console::message(
            "%s settings <name> (current: %s)\n"
            "%s method rectangle|trapezoid (current: %s)\n"
            "%s fps <f> (current: %f)\n"
            "%s exposure <f> (current: %f)\n"
            "%s strength <f> (current: %f)\n",
            arg0, target_ ? target_->name().c_str() : "(none)",
            arg0, method_ == OutSamplerStream::Method::Rectangle ? "rectangle" : "trapezoid",
            arg0, out_fps_,
            arg0, exposure_,
            arg0, strength_);
    }

    std::vector<std::string> edit_subcommands() const override {
        return {"settings", "method", "fps", "exposure", "strength"};
    }

private:
    std::shared_ptr<RecordingSetting> target_;
    OutSamplerStream::Method method_;
    double out_fps_;
    double exposure_;
    double strength_;
};

// 5. multi — fan-out to multiple child recording settings
class MultiSetting : public RecordingSetting {
public:
    MultiSetting(std::string name, bool is_protected)
        : RecordingSetting(std::move(name), is_protected) {}

    std::shared_ptr<OutVideoStream> create_stream(
        const OutputPathValues& pv, double fps, const std::shared_ptr<WorkerPool>& pool) override {
        std::vector<std::shared_ptr<OutVideoStream>> kids;
        for (const auto& s : targets_) {
            if (auto st = s->create_stream(pv, fps, pool)) kids.push_back(std::move(st));
        }
        return std::make_shared<OutMultiStream>(std::move(kids));
    }

    void console_edit(const CommandArgs& args) override {
        int argc = args.argc();
        const char* arg0 = args.argv(0);
        if (argc >= 2) {
            const char* arg1 = args.argv(1);
            if (iequals(arg1, "add") && argc >= 3) {
                auto s = RecordingSettingsManager::instance().get_by_name(args.argv(2));
                if (!s || s.get() == this) { console::warning("AFXERROR: Invalid setting %s.\n", args.argv(2)); return; }
                targets_.push_back(std::move(s));
                return;
            } else if (iequals(arg1, "remove") && argc >= 3) {
                const char* rem = args.argv(2);
                targets_.erase(std::remove_if(targets_.begin(), targets_.end(),
                    [&](const auto& p) { return iequals(p->name(), rem); }), targets_.end());
                return;
            } else if (iequals(arg1, "print")) {
                for (const auto& s : targets_) console::message("%s\n", s->name().c_str());
                return;
            }
        }
        console::message("%s add <settingName>\n%s remove <settingName>\n%s print\n", arg0, arg0, arg0);
    }

    std::vector<std::string> edit_subcommands() const override {
        return {"add", "remove", "print"};
    }

private:
    std::vector<std::shared_ptr<RecordingSetting>> targets_;
};

// 6. interleave — forwards frames to shared output setting
class InterleaveSetting : public RecordingSetting {
public:
    InterleaveSetting(std::string name, std::shared_ptr<RecordingSetting> target, size_t count)
        : RecordingSetting(std::move(name), false), target_(std::move(target)), count_(count) {}

    std::shared_ptr<OutVideoStream> create_stream(
        const OutputPathValues& pv, double fps, const std::shared_ptr<WorkerPool>& pool) override {
        return target_ ? target_->create_stream(pv, fps * static_cast<double>(count_), pool) : nullptr;
    }

    void console_edit(const CommandArgs& args) override {
        int argc = args.argc();
        const char* arg0 = args.argv(0);
        if (argc >= 3 && iequals(args.argv(1), "settings")) {
            auto s = RecordingSettingsManager::instance().get_by_name(args.argv(2));
            if (!s || s.get() == this) { console::warning("AFXERROR: Invalid setting %s.\n", args.argv(2)); return; }
            target_ = std::move(s);
            return;
        }
        console::message("%s settings <settingName>\nCurrent value: %s\n",
                         arg0, target_ ? target_->name().c_str() : "(none)");
    }

    std::vector<std::string> edit_subcommands() const override {
        return {"settings"};
    }

private:
    std::shared_ptr<RecordingSetting> target_;
    size_t count_ = 1;
};

} // namespace

bool RecordingSettingsManager::CI_Less::operator()(const std::string& a, const std::string& b) const {
    return stricmp_ascii(a.c_str(), b.c_str()) < 0;
}

RecordingSettingsManager& RecordingSettingsManager::instance() {
    static RecordingSettingsManager inst;
    return inst;
}

RecordingSettingsManager::RecordingSettingsManager() {
    auto add_s = [&](std::shared_ptr<RecordingSetting> s) {
        settings_[s->name()] = std::move(s);
    };

    auto classic = std::make_shared<ClassicSetting>();
    add_s(classic);

    default_setting_ = std::make_shared<DefaultSetting>(classic);
    add_s(default_setting_);

    // 100% 1-to-1 built-in HLAE FFmpeg presets (using system ffmpeg)
    add_s(std::make_shared<FfmpegSetting>("afxFfmpeg", true,
        "-c:v libx264 -preset slow -crf 22 {QUOTE}{AFX_OUTPUT_FILE}{QUOTE}", "{STREAM_PATH}/video.mp4"));
    add_s(std::make_shared<FfmpegSetting>("afxFfmpegYuv420p", true,
        "-c:v libx264 -pix_fmt yuv420p -preset slow -crf 22 {QUOTE}{AFX_OUTPUT_FILE}{QUOTE}", "{STREAM_PATH}/video.mp4"));
    add_s(std::make_shared<FfmpegSetting>("afxFfmpegLosslessFast", true,
        "-c:v libx264rgb -preset ultrafast -crf 0 {QUOTE}{AFX_OUTPUT_FILE}{QUOTE}", "{STREAM_PATH}/video.mp4"));
    add_s(std::make_shared<FfmpegSetting>("afxFfmpegLosslessBest", true,
        "-c:v libx264rgb -preset veryslow -crf 0 {QUOTE}{AFX_OUTPUT_FILE}{QUOTE}", "{STREAM_PATH}/video.mp4"));
    add_s(std::make_shared<FfmpegSetting>("afxFfmpegRaw", true,
        "-c:v rawvideo {QUOTE}{AFX_OUTPUT_FILE}{QUOTE}", "{STREAM_PATH}/video.avi"));
    add_s(std::make_shared<FfmpegSetting>("afxFfmpegHuffyuv", true,
        "-c:v huffyuv {QUOTE}{AFX_OUTPUT_FILE}{QUOTE}", "{STREAM_PATH}/video.avi"));
    add_s(std::make_shared<FfmpegSetting>("afxFfmpegProres422Proxy", true,
        "-c:v prores_ks -profile:v 0 -pix_fmt yuv422p10le {QUOTE}{AFX_OUTPUT_FILE}{QUOTE}", "{STREAM_PATH}/video.mov"));
    add_s(std::make_shared<FfmpegSetting>("afxFfmpegProres422LT", true,
        "-c:v prores_ks -profile:v 1 -pix_fmt yuv422p10le {QUOTE}{AFX_OUTPUT_FILE}{QUOTE}", "{STREAM_PATH}/video.mov"));
    add_s(std::make_shared<FfmpegSetting>("afxFfmpegProres422", true,
        "-c:v prores_ks -profile:v 2 -pix_fmt yuv422p10le {QUOTE}{AFX_OUTPUT_FILE}{QUOTE}", "{STREAM_PATH}/video.mov"));
    add_s(std::make_shared<FfmpegSetting>("afxFfmpegProres422HQ", true,
        "-c:v prores_ks -profile:v 3 -pix_fmt yuv422p10le {QUOTE}{AFX_OUTPUT_FILE}{QUOTE}", "{STREAM_PATH}/video.mov"));
    add_s(std::make_shared<FfmpegSetting>("afxFfmpegProres4444", true,
        "-c:v prores_ks -profile:v 4 -pix_fmt yuv444p10le {QUOTE}{AFX_OUTPUT_FILE}{QUOTE}", "{STREAM_PATH}/video.mov"));
    add_s(std::make_shared<FfmpegSetting>("afxFfmpegProres4444Alpha", true,
        "-c:v prores_ks -profile:v 4 -pix_fmt yuva444p10le {QUOTE}{AFX_OUTPUT_FILE}{QUOTE}", "{STREAM_PATH}/video.mov"));
    add_s(std::make_shared<FfmpegSetting>("afxFfmpegProres", true,
        "-c:v prores_ks -profile:v 4 -q:v 9 -pix_fmt yuv444p10le {QUOTE}{AFX_OUTPUT_FILE}{QUOTE}", "{STREAM_PATH}/video.mov"));
    add_s(std::make_shared<FfmpegSetting>("afxFfmpegProresAlpha", true,
        "-c:v prores_ks -profile:v 4 -q:v 9 -pix_fmt yuva444p10le {QUOTE}{AFX_OUTPUT_FILE}{QUOTE}", "{STREAM_PATH}/video.mov"));

    add_s(std::make_shared<SamplerSetting>("afxSampler30", true, default_setting_,
        OutSamplerStream::Method::Trapezoid, 30.0, 1.0, 1.0));
}

std::shared_ptr<RecordingSetting> RecordingSettingsManager::get_by_name(const char* name) const {
    if (!name) return nullptr;
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = settings_.find(name);
    return it != settings_.end() ? it->second : nullptr;
}

std::shared_ptr<RecordingSetting> RecordingSettingsManager::default_setting() const {
    return default_setting_;
}

std::vector<std::string> RecordingSettingsManager::list_names() const {
    std::lock_guard<std::mutex> lk(mutex_);
    std::vector<std::string> names;
    names.reserve(settings_.size());
    for (const auto& kv : settings_) {
        names.push_back(kv.second ? kv.second->name() : kv.first);
    }
    return names;
}

std::vector<std::string> RecordingSettingsManager::list_removable_names() const {
    std::lock_guard<std::mutex> lk(mutex_);
    std::vector<std::string> names;
    for (const auto& kv : settings_) {
        if (kv.second && !kv.second->is_protected()) {
            names.push_back(kv.second->name());
        }
    }
    return names;
}

void RecordingSettingsManager::console(const CommandArgs& args) {
    int argc = args.argc();
    const char* arg0 = args.argv(0);

    if (argc >= 2) {
        const char* arg1 = args.argv(1);
        if (iequals(arg1, "print")) {
            std::vector<std::pair<std::string, bool>> snapshot;
            {
                std::lock_guard<std::mutex> lk(mutex_);
                snapshot.reserve(settings_.size());
                for (const auto& kv : settings_) {
                    snapshot.emplace_back(kv.second->name(), kv.second->is_protected());
                }
            }
            for (const auto& kv : snapshot) {
                console::message("%s%s\n", kv.first.c_str(),
                                 kv.second ? " (protected)" : "");
            }
            return;
        } else if (iequals(arg1, "edit") && argc >= 3) {
            auto s = get_by_name(args.argv(2));
            if (!s) {
                console::warning("AFXERROR: There is no recording setting named %s.\n", args.argv(2));
                return;
            }
            SubCommandArgs sub(args, 3);
            s->console_edit(sub);
            return;
        } else if (iequals(arg1, "remove") && argc >= 3) {
            std::lock_guard<std::mutex> lk(mutex_);
            auto it = settings_.find(args.argv(2));
            if (it == settings_.end()) {
                console::warning("AFXERROR: There is no recording setting named %s.\n", args.argv(2));
                return;
            }
            if (it->second->is_protected()) {
                console::warning("AFXERROR: Setting %s is protected and thus can not be deleted.\n", args.argv(2));
                return;
            }
            settings_.erase(it);
            return;
        } else if (iequals(arg1, "add")) {
            if (argc >= 3) {
                const char* kind = args.argv(2);
                auto validate_name_locked = [&](const char* nm) -> bool {
                    if (istarts_with(nm, "afx")) {
                        console::warning("AFXERROR: Custom presets must not begin with \"afx\".\n");
                        return false;
                    }
                    if (settings_.find(nm) != settings_.end()) {
                        console::warning("AFXERROR: There is already a setting named %s\n", nm);
                        return false;
                    }
                    return true;
                };
                if (iequals(kind, "ffmpeg") && argc == 5) {
                    std::lock_guard<std::mutex> lk(mutex_);
                    if (validate_name_locked(args.argv(3))) {
                        auto s = std::make_shared<FfmpegSetting>(args.argv(3), false, args.argv(4),
                                                                 "{STREAM_PATH}/video.mp4", false);
                        settings_[s->name()] = std::move(s);
                    }
                    return;
                } else if (iequals(kind, "ffmpegEx") && argc == 5) {
                    std::lock_guard<std::mutex> lk(mutex_);
                    if (validate_name_locked(args.argv(3))) {
                        auto s = std::make_shared<FfmpegSetting>(args.argv(3), false, args.argv(4),
                                                                 "{STREAM_PATH}/video.mp4", true);
                        settings_[s->name()] = std::move(s);
                    }
                    return;
                } else if (iequals(kind, "sampler") && argc == 4) {
                    std::lock_guard<std::mutex> lk(mutex_);
                    if (validate_name_locked(args.argv(3))) {
                        auto s = std::make_shared<SamplerSetting>(
                            args.argv(3), false, default_setting_,
                            OutSamplerStream::Method::Trapezoid, 30.0, 1.0, 1.0);
                        settings_[s->name()] = std::move(s);
                    }
                    return;
                } else if (iequals(kind, "multi") && argc == 4) {
                    std::lock_guard<std::mutex> lk(mutex_);
                    if (validate_name_locked(args.argv(3))) {
                        auto s = std::make_shared<MultiSetting>(args.argv(3), false);
                        settings_[s->name()] = std::move(s);
                    }
                    return;
                } else if (iequals(kind, "interleave") && argc >= 4) {
                    std::lock_guard<std::mutex> lk(mutex_);
                    size_t cnt = static_cast<size_t>(argc - 3);
                    for (int i = 3; i < argc; ++i) {
                        if (!validate_name_locked(args.argv(i))) return;
                    }
                    auto root = std::make_shared<InterleaveSetting>(args.argv(3), default_setting_, cnt);
                    settings_[root->name()] = root;
                    for (int i = 4; i < argc; ++i) {
                        settings_[args.argv(i)] = std::make_shared<InterleaveSetting>(args.argv(i), root, 1);
                    }
                    return;
                }
            }
            console::message(
                "%s add ffmpeg <name> \"<options>\"\n"
                "%s add ffmpegEx <name> \"<options>\"\n"
                "%s add sampler <name>\n"
                "%s add multi <name>\n"
                "%s add interleave <name> [<name2> ...]\n",
                arg0, arg0, arg0, arg0, arg0);
            return;
        }
    }

    console::message(
        "%s print - List currently registered settings\n"
        "%s edit <name> [...] - Edit setting.\n"
        "%s remove <name> - Remove setting.\n"
        "%s add [...] - Add a setting.\n",
        arg0, arg0, arg0, arg0);
}

} // namespace hinaww

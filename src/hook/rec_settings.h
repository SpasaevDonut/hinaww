#pragma once

#include "hook/console.h"
#include "hook/image_output.h"
#include "hook/output_path.h"

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace hinaww {

class RecordingSetting : public std::enable_shared_from_this<RecordingSetting> {
public:
    RecordingSetting(std::string name, bool is_protected)
        : name_(std::move(name)), protected_(is_protected) {}
    virtual ~RecordingSetting() = default;

    const std::string& name() const { return name_; }
    bool is_protected() const { return protected_; }

    virtual std::shared_ptr<OutVideoStream> create_stream(
        const OutputPathValues& path_values,
        double framerate,
        const std::shared_ptr<WorkerPool>& pool) = 0;

    virtual void console_edit(const CommandArgs& args) = 0;
    virtual std::vector<std::string> edit_subcommands() const { return {}; }
    virtual std::string describe() const { return name_; }

protected:
    std::string name_;
    bool protected_ = false;
};

class RecordingSettingsManager {
public:
    static RecordingSettingsManager& instance();

    std::shared_ptr<RecordingSetting> get_by_name(const char* name) const;
    std::shared_ptr<RecordingSetting> default_setting() const;
    std::vector<std::string> list_names() const;
    std::vector<std::string> list_removable_names() const;

    void console(const CommandArgs& args);

private:
    RecordingSettingsManager();

    struct CI_Less {
        bool operator()(const std::string& a, const std::string& b) const;
    };

    mutable std::mutex mutex_;
    std::map<std::string, std::shared_ptr<RecordingSetting>, CI_Less> settings_;
    std::shared_ptr<RecordingSetting> default_setting_;
};

} // namespace hinaww

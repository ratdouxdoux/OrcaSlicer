#pragma once

#include "AIOpenSCAD.hpp"
#include "libslic3r/AIModelFeatures.hpp"
#include <map>
#include <memory>
#include <vector>

namespace Slic3r::AIPrintAssistant {

// All candidate work is private to the worker. Only the winning meshes cross the
// import boundary. Allocate scratch Model IDs on the caller's thread.
class DesignBuild
{
public:
    struct Placement {
        DynamicPrintConfig config;
        Transform3d linear = Transform3d::Identity();
    };
    using Placements = std::map<std::string, Placement>;
    struct Result
    {
        bool                            ok = false;
        int                             score = 0;
        std::string                     code;
        std::string                     view;
        std::vector<GeneratedPart>      built;
        std::vector<OpenSCADRun::Result> outcomes;
        nlohmann::json                  report;
    };
    DesignBuild(GenerateModelRequest           request,
                DynamicPrintConfig             config,
                Vec3d                          bed,
                const boost::filesystem::path& executable     = find_openscad(),
                bool                           visual         = false,
                Placements                     placements     = {},
                bool                           print_guidance = true);
    ~DesignBuild();
    DesignBuild(const DesignBuild&) = delete;
    DesignBuild& operator=(const DesignBuild&) = delete;
    void cancel() { m_cancel.store(true); }
    bool done() const { return m_done.load(); }
    size_t index() const { return m_index.load(); }
    Result take();

private:
    Result build(const GenerateModelRequest& request, const std::string& code);
    std::atomic<bool>       m_done{false}, m_cancel{false};
    std::atomic<size_t>     m_index{0};
    DynamicPrintConfig      m_config;
    Placements              m_placements;
    Vec3d                   m_bed;
    boost::filesystem::path m_executable;
    bool                    m_print_guidance;
    Model                   m_scratch;
    Result                  m_result;
    std::thread             m_thread;
};

// Repair only actionable, pre-import failures of a locally generated draft.
bool source_repair_needed(const nlohmann::json& report);

// One failed draft at a time, never an object in the project. Repairs cannot
// silently change the target, part list or the dimensions they are judged on.
class DesignRepair
{
public:
    void clear();
    bool pending() const { return m_draft.has_value(); }
    // An invalid initial measurement schema has not produced a draft mesh.
    // Keep the checked source and part list locally for one metadata-only correction.
    bool needs_specification() const { return pending() && m_invalid_spec; }
    GenerateModelRequest parse_new(const nlohmann::json& arguments, const std::string& prompt);
    GenerateModelRequest retry(const nlohmann::json& arguments);
    void failed(const GenerateModelRequest& request, nlohmann::json& result);
    // Schema/edit errors rejected before a worker even starts have a separate
    // budget so that they cannot spend unlimited rounds on the same draft.
    void rejected(nlohmann::json& result);
    bool exhausted() const { return m_exhausted; }

private:
    std::optional<GenerateModelRequest> m_draft;
    // Computed only from the last local check. A caller cannot nominate
    // a passing measurement for a different test.
    nlohmann::json m_probe_options = nlohmann::json::array();
    std::string m_last_error;
    unsigned    m_tries = 0;
    unsigned    m_rejected = 0;
    bool        m_invalid_spec = false;
    std::string m_prompt;
    bool        m_exhausted = false;
};

} // namespace Slic3r::AIPrintAssistant

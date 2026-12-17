#pragma once

#include "libslic3r/AIGeneratedModel.hpp"
#include "libslic3r/AIModelFeatures.hpp"
#include "libslic3r/AIPrintRisks.hpp"
#include <atomic>
#include <chrono>
#include <map>
#include <memory>
#include <optional>
#include <thread>
#include <wx/timer.h>

namespace Slic3r::GUI {
class Plater;
bool ai_print_guidance_enabled();
bool ai_risk_check_enabled();
// Capture on the GUI thread before generating a design. A replacement keeps its object's and part's overrides.
DynamicPrintConfig                  ai_design_config(Plater& plater, const ModelVolume* generated_part = nullptr);
nlohmann::json                      ai_plate_context(Plater& plater);
nlohmann::json                      ai_slice_status(Plater& plater);
nlohmann::json                      ai_read_slice_tool(Plater& plater, const std::string& name, const nlohmann::json& arguments);
// Runs the native Slice plate action. Slicing continues in the background; it may not start when a check blocks it.
void                                ai_start_slice(Plater& plater);
// Result of slice_plate once slicing is idle: the slice summary with native warnings, or the reason there is no slice.
nlohmann::json                      ai_slice_outcome(Plater& plater);
// Searches the bundled knowledge base, defaulting to the active printer's machine family.
nlohmann::json                      ai_search_knowledge(const nlohmann::json& arguments);
// parts, when given, receives what the context id is made of, piece by piece.
AIPrintAssistant::ModelToolContext  ai_model_context(Plater& plater, bool include_selection = true, AIPrintAssistant::ContextParts* parts = nullptr);
nlohmann::json                      ai_model_tools(Plater& plater);
AIPrintAssistant::PreparedModelEdit ai_prepare_model_edit(Plater&                                 plater,
                                                          const AIPrintAssistant::ModelOperation& operation,
                                                          const AIPrintAssistant::WorkedMesh*     worked = nullptr);
void           ai_commit_model_edit(Plater& plater, AIPrintAssistant::PreparedModelEdit&& edit, const std::string& snapshot_name);
nlohmann::json ai_run_native_model_tool(Plater& plater, const AIPrintAssistant::ModelOperation& operation);
// Parts made by generate_model in this session, with their OpenSCAD code.
AIPrintAssistant::GeneratedModels& ai_generated_models();
// The generated part of object_id. Throws unless exactly one of its parts still matches its code.
const ModelVolume& ai_generated_part(Plater& plater, const std::string& object_id);
// The objects of the generated design that object_id belongs to, as the project has them now: one for
// a design that is one solid, one for each part otherwise.
std::vector<AIPrintAssistant::PlacedPart> ai_generated_set(Plater& plater, const std::string& object_id);
nlohmann::json     ai_model_source(Plater& plater, const nlohmann::json& arguments);
// Whether get_model_features has reported this feature for the object in this session.
bool ai_reported_feature(const std::string& object_id, const std::string& feature_id);
// The report last made of an object's features, while the object and its settings are as it found them;
// null when its features have not been read or no longer hold.
const AIPrintAssistant::FeatureReport* ai_fresh_feature_report(Plater& plater, const std::string& object_id);
// Effective support settings, optionally with a proposed change at process or object scope.
AIPrintAssistant::RiskInputs ai_support_state(Plater& plater, const ModelObject& object,
                                              const DynamicPrintConfig* changes = nullptr, bool shared = false);
// The enclosed cavities of an object that no support blocker covers, from its report while that holds.
std::vector<std::string> ai_open_cavities(Plater& plater, const std::string& object_id);
// What the fixed rules find wrong with an object as it would print now: its height always, and what its
// features say once they have been read and still hold.
std::vector<AIPrintAssistant::PrintRisk> ai_print_risks(Plater& plater, const ModelObject& object);
// The risks in a sentence or two for the user, in the application's language.
std::string ai_print_risk_text(const std::string& object_name, const std::vector<AIPrintAssistant::PrintRisk>& risks);
// The most triangles in an object's solid parts that its features are read from.
size_t ai_feature_triangle_limit();
// The place of a reported feature as a mesh in world millimetres, for marking it in the 3D view:
// empty when get_model_features has not reported it or the object has changed since. underside
// says whether it faces down, so that it is looked at from below.
indexed_triangle_set ai_feature_mark(Plater& plater, const std::string& object_id, const std::string& feature_id, bool* underside = nullptr);
// get_model_features: detects an active-plate object's features before slicing.
// A report already cached for the object answers at once. Otherwise detection
// runs on a worker thread over a copy of the model, so the window stays
// responsive and the user can stop it. Create, poll and take on the UI thread.
class AIFeatureDetection
{
public:
    AIFeatureDetection(Plater& plater, const nlohmann::json& arguments);
    ~AIFeatureDetection();
    AIFeatureDetection(const AIFeatureDetection&)            = delete;
    AIFeatureDetection& operator=(const AIFeatureDetection&) = delete;

    bool done() const { return m_done.load(); }
    void cancel() { m_cancel.store(true); }
    // Keeps the finished report for the object; throws what detection threw. The report stays cached
    // for add_feature_modifier and the risk checks until the object's geometry or settings change.
    void store();
    // The tool result, after store().
    nlohmann::json take();

private:
    std::string                                    m_object_id;
    std::vector<std::string>                       m_kinds;
    size_t                                         m_limit = 8;
    Model                                          m_model; // The worker's copy; meshes are shared and immutable.
    std::atomic<bool>                              m_cancel{false}, m_done{false};
    std::optional<AIPrintAssistant::FeatureReport> m_report;
    std::string                                    m_error;
    std::thread                                    m_thread;
};

// Works out the geometry of a simplify, boolean or cut operation on a worker thread, so that the window stays
// usable while a dense part is worked on. The worker is handed the meshes alone, which are never
// changed in place; the model is edited afterwards, in the window's thread, by ai_prepare_model_edit.
class AIEditMeshWork
{
public:
    // Nothing when the operation has no mesh work. Throws what makes the edit impossible now.
    static std::unique_ptr<AIEditMeshWork> start(Plater& plater, const AIPrintAssistant::ModelOperation& operation);
    // The caller keeps a stopped job until done() because a boolean or a single hull may still be running.
    ~AIEditMeshWork();
    AIEditMeshWork(const AIEditMeshWork&)            = delete;
    AIEditMeshWork& operator=(const AIEditMeshWork&) = delete;

    bool done() const { return m_done.load(); }
    void cancel() { m_cancel.store(true); }
    // The finished work; throws what the work threw.
    const AIPrintAssistant::WorkedMesh& worked() const;
    // How long the worker took.
    double seconds() const { return m_seconds; }

private:
    explicit AIEditMeshWork(AIPrintAssistant::MeshWork work);
    AIPrintAssistant::MeshWork                  m_work;
    std::atomic<bool>                           m_cancel{false}, m_done{false};
    std::optional<AIPrintAssistant::WorkedMesh> m_worked;
    std::string                                 m_error;
    double                                      m_seconds = 0.;
    std::thread                                 m_thread;
};

// Reads the features of the active plate's objects in the background, one object at a time, so that
// the fixed rules can warn about supports before the user has asked the assistant anything. It waits
// for the project to settle, stands back while the plate is sliced or the sliced view is open, and
// never reads an object twice in the same state. Everything here runs on the UI thread; the reading
// itself is AIFeatureDetection's worker.
class AIPrintRiskMonitor
{
public:
    explicit AIPrintRiskMonitor(Plater& plater);
    ~AIPrintRiskMonitor();
    AIPrintRiskMonitor(const AIPrintRiskMonitor&)            = delete;
    AIPrintRiskMonitor& operator=(const AIPrintRiskMonitor&) = delete;

    // The project or its settings changed: what no longer holds is read again once the changes settle.
    void update();
    // Slicing needs the processor: a reading in flight is stopped and started again afterwards.
    void pause();
    // In a scripted session the monitor stays off, so that runs repeat exactly, unless the script asks for it.
    static void allow_in_scripts(bool allow);

private:
    void tick();
    void stop_run();
    bool allowed() const;

    Plater&                                              m_plater;
    wxTimer                                              m_timer;
    std::unique_ptr<AIFeatureDetection>                  m_run;
    std::string                                          m_object; // the object being read
    std::uint64_t                                        m_state = 0; // and the state it was in when the reading began
    // Readings that were stopped and are still winding down: joined once they are done, not while the user waits.
    std::vector<std::unique_ptr<AIFeatureDetection>>     m_stopped;
    // Objects that could not be read, with the state they were in, so that they are not tried again as they are.
    std::map<std::string, std::uint64_t>                 m_failed;
    std::chrono::steady_clock::time_point                m_not_before;
    bool                                                 m_changed = false;
};
} // namespace Slic3r::GUI

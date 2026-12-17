#pragma once

#include "Model.hpp"
#include "CutUtils.hpp"
#include "MixedFilament.hpp"
#include <array>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <nlohmann/json.hpp>

namespace Slic3r::AIPrintAssistant {
struct FeatureReport;

struct ModelToolContext
{
    std::string    id;
    nlohmann::json data;
};

struct ModelOperation
{
    std::string    context_id, operation, object_id, volume_id;
    nlohmann::json parameters;
};

// Stable, discoverable schemas for native operations. Opening an editor is
// explicitly distinct from applying a parameterized edit.
nlohmann::json   model_tool_catalog();
nlohmann::json   model_operation_schema();
ModelOperation   parse_model_operation(const nlohmann::json& arguments);
// What a context id is made of, by name: each object's and volume's settings, stamps,
// mesh and transform, and the application's state. A recorded run compares two of
// these to say which piece changed when an id did.
using ContextParts = std::map<std::string, std::string>;
// before and after of every piece that differs, missing on one side included.
nlohmann::json   changed_context_parts(const ContextParts& before, const ContextParts& after);
ModelToolContext capture_model_tool_context(const Model&                    model,
                                            const std::vector<std::string>& selected_object_ids,
                                            const std::vector<std::string>& colors,
                                            const MixedFilamentManager&     mixes,
                                            const std::string&              project_state = {},
                                            ContextParts*                   parts         = nullptr);

// The most triangles in what an operation works on: the part for simplify, the two parts for boolean,
// the object's solid parts for cut and text. Simplify, boolean and cut run on a worker that shares
// only immutable meshes. Text takes about half a second on a dense ball of five million triangles.
inline constexpr size_t MAX_SIMPLIFY_TRIANGLES = 5000000;
inline constexpr size_t MAX_BOOLEAN_TRIANGLES  = 5000000;
inline constexpr size_t MAX_CUT_TRIANGLES      = 5000000;
inline constexpr size_t MAX_TEXT_TRIANGLES     = 5000000;

// Both mesh edits and feature detection count solid and negative volumes, excluding modifiers and blockers.
size_t solid_triangles(const ModelObject& object);
// 0 for an operation without a limit.
size_t edit_triangle_limit(const std::string& operation);

// What simplify, boolean and cut work out from meshes alone. A model's objects get their IDs from a counter
// that only the main thread may use, so the model stays there; the meshes are shared and never changed
// in place, and working on them is safe anywhere.
struct MeshWork
{
    std::string                         operation; // simplify, boolean or cut
    std::shared_ptr<const TriangleMesh> mesh;      // The part the result goes into.
    std::shared_ptr<const TriangleMesh> other;     // boolean: the part combined with it.
    Transform3d                         other_to_mesh = Transform3d::Identity();
    std::string                         mode;      // boolean: union, difference or intersection
    double                              reduction_percent = 0.;

    std::shared_ptr<const Cut::PlaneInput> cut;

    // Whether both describe the same work on the very same meshes.
    bool same(const MeshWork& rhs) const;
};
struct WorkedMesh
{
    MeshWork                            from;
    std::shared_ptr<const TriangleMesh> mesh;
    // A part given a new mesh does not work out its hull itself, and the hull of a dense round part takes seconds.
    std::shared_ptr<const TriangleMesh> hull;
    std::shared_ptr<const Cut::PlaneResult> cut;
    size_t triangles() const;
};
// The mesh work of an operation, or nothing when it has none. Throws what makes the operation
// impossible, its triangle limit included, so that nothing is started in vain.
std::optional<MeshWork> mesh_work(const Model& model, const ModelOperation& operation);
// Cancellation is checked during simplify and between cut parts and hulls. A boolean finishes in full.
WorkedMesh work_mesh(const MeshWork& work, const std::function<void()>& throw_on_cancel = nullptr);

struct PreparedModelEdit
{
    Model                model;
    MixedFilamentManager mixes;
    bool                 model_changed = false;
    bool                 mixes_changed = false;
    nlohmann::json       result;
};

// One checkpoint spans all automatic edits in a live preview, including preset
// changes. Keep it until restore succeeds; a failed restore must remain retryable.
struct PreviewCheckpoint
{
    PreparedModelEdit                 state;
    std::array<DynamicPrintConfig, 3> presets; // process, filament, printer
};

class LivePreview
{
public:
    LivePreview(PreviewCheckpoint before, std::string state_id);
    // False once the project changed outside the preview; restoring the
    // checkpoint would then overwrite those edits.
    bool                     current(const std::string& state_id) const { return state_id == m_state_id; }
    void                     verify(const std::string& state_id) const;
    void                     record(const std::string& state_id);
    void                     accept(const std::string& state_id);
    const PreviewCheckpoint& before(const std::string& state_id) const;
    bool                     pending() const { return m_pending; }
    size_t                   steps() const { return m_steps; }

private:
    PreviewCheckpoint m_before;
    std::string       m_state_id;
    size_t            m_steps   = 0;
    bool              m_pending = true;
};

// The model context ids the assistant has read, usable for as long as nobody but
// the assistant changes the project. Every edit gives the context a new id, and
// an edit of the assistant's own tells it nothing a fresh read would: refusing the
// id it holds costs a failed call and a read after each of its edits.
class HeldContexts
{
public:
    // The project as it stands, before the assistant reads or edits it. Every id
    // is forgotten when it is not as the assistant last read or left it.
    void sync(const std::string& state_id);
    // An id handed to the assistant by a read of the project as it stands.
    void issue(const std::string& context_id, const std::string& state_id);
    // The project as an edit of the assistant's own left it.
    void edited(const std::string& state_id) { m_state_id = state_id; }
    bool holds(const std::string& context_id) const { return m_ids.count(context_id) > 0; }
    void clear();
    // For a recorded run: the ids held and the project they are held for.
    const std::set<std::string>& ids() const { return m_ids; }
    const std::string&           state() const { return m_state_id; }

private:
    std::set<std::string> m_ids;
    std::string           m_state_id;
};

// Work on copies. The caller rechecks context, snapshots, then commits on the UI
// thread. Font paths and the active plate's world-space surface centre are
// supplied by the application, never guessed by the model. The plate centre is
// required when creating a new object without an explicit position. Modifier
// operations need the target object's effective settings, and
// add_feature_modifier the object's current feature report. Mesh work done beforehand
// is used when it was done on the meshes the model still has, and refused otherwise;
// without it the work is done here.
PreparedModelEdit prepare_model_edit(const Model&                    model,
                                     const MixedFilamentManager&     mixes,
                                     const std::vector<std::string>& colors,
                                     const ModelOperation&           operation,
                                     const std::string&              resource_directory,
                                     const std::optional<Vec3d>&     new_object_plate_center = std::nullopt,
                                     const DynamicPrintConfig*       object_settings         = nullptr,
                                     const FeatureReport*            features                = nullptr,
                                     const WorkedMesh*               worked                  = nullptr,
                                     bool                            print_guidance          = true);

} // namespace Slic3r::AIPrintAssistant

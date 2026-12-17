#pragma once

#include <map>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "ObjectID.hpp"
#include "PrintConfig.hpp"

namespace Slic3r {
class ModelObject;

namespace AIPrintAssistant {

// Printer settings are classified so they can be shown, but the assistant never
// edits them: no context is captured in Scope::Printer.
enum class Scope { Object, Process, Filament, Printer };
const char*    scope_name(Scope scope);
bool           setting_in_scope(const std::string& key, Scope scope);
// Process settings whose defaults already print well, from Snapmaker's print
// experts. The assistant changes one only after the user confirms that change.
const std::vector<std::string>& keep_default_settings();
bool                            keep_default_setting(const std::string& key);
nlohmann::json setting_value(const ConfigBase& config, const std::string& key);
void           assign_setting(DynamicPrintConfig& config, const std::string& key, const nlohmann::json& value);

// A context ID is the start of a hash of the state it stands for, and the model has to copy
// it back. At the hash's 64 characters a model got one character wrong often enough to matter,
// and then kept sending its own wrong copy: the cause of every refusal that a fresh read did
// not cure. Twelve characters tell two states apart just as surely and are copied correctly.
constexpr size_t CONTEXT_ID_LENGTH = 12;
// The ID as the model sent it, without the spaces or capitals a copy can pick up.
std::string      tidy_context_id(std::string id);

// All capture/commit operations run on the UI thread. Only public_context is
// sent to the provider; the complete configuration below never leaves the app.
struct Context
{
    bool                 read_only = false;
    bool                 print_guidance = true;
    Scope                scope     = Scope::Object;
    std::string          target_identity;
    t_config_option_keys editable_keys;
    ObjectID             object_id;
    std::string          id;
    nlohmann::json       public_context;
    DynamicPrintConfig   inherited;
    DynamicPrintConfig   effective;
    DynamicPrintConfig   overrides;
};

// Why one setting changes. Every proposed change carries one, so nothing is
// changed without a stated ground, and the panel shows it beside the old and
// new value.
struct ChangeNote
{
    std::string why;       // one sentence for the user
    std::string basis;     // one of change_bases()
    std::string reference; // the feature id, the warning, the user's words, the knowledge entry id or the setting key
    std::string impact;    // small, medium or large: how far the print is expected to change
};
const std::vector<std::string>& change_bases();

struct Proposal
{
    std::string                       context_id;
    std::string                       object_id;
    std::string                       outcome;
    std::string                       explanation;
    DynamicPrintConfig                changes;
    std::map<std::string, ChangeNote> notes; // by setting key
};

struct Transaction
{
    Scope                scope = Scope::Object;
    std::string          target_identity;
    ObjectID             object_id;
    DynamicPrintConfig   before;
    DynamicPrintConfig   after;
    t_config_option_keys changed_keys;
};

// Throws std::runtime_error for unsupported geometry/configuration or proposals.
Context capture_context(const DynamicPrintConfig& inherited,
                        const ModelObject&        object,
                        Scope                     scope           = Scope::Object,
                        const DynamicPrintConfig* target          = nullptr,
                        const std::string&        target_identity = {},
                        const nlohmann::json&     image_context   = nlohmann::json::array(),
                        bool                      print_guidance  = true);
// Global presets do not require printable geometry or a selected object.
Context capture_preset_context(const DynamicPrintConfig& inherited,
                               Scope                     scope,
                               const DynamicPrintConfig& target,
                               const std::string&        target_identity = {},
                               const nlohmann::json&     image_context   = nlohmann::json::array(),
                               bool                      print_guidance  = true);
// Resolve a stable ID among the active plate's objects. Without an ID, only a
// sole distinct object is inferred; empty/ambiguous plates return nullptr.
ModelObject* resolve_settings_object(const std::vector<ModelObject*>& plate_objects, const std::string& object_id = {});
// Inspection remains available on empty/multi-object plates and for geometry
// that is not yet supported for automatic settings edits.
Context        capture_read_context(const DynamicPrintConfig& inherited,
                                    const ModelObject*        object,
                                    Scope                     scope,
                                    const DynamicPrintConfig* target          = nullptr,
                                    const std::string&        target_identity = {},
                                    const nlohmann::json&     image_context   = nlohmann::json::array(),
                                    bool                      print_guidance  = true);
nlohmann::json proposal_schema();
nlohmann::json parse_json(const std::string& text, size_t size_limit = 64 * 1024);
Proposal       parse_proposal(const std::string& text);

// The keep-default settings a proposal would change in this context.
t_config_option_keys keep_default_changes(const Context& current, const Proposal& proposal);
// Prepare sparse object overrides or a complete edited preset, without mutating
// live state. The GUI commits through the corresponding native configuration UI.
// A change to a keep-default setting is refused unless its key is in
// confirmed_defaults, the changes the user has just approved.
DynamicPrintConfig prepare_apply(const Context&              current,
                                 const Proposal&             proposal,
                                 Transaction&                transaction,
                                 const t_config_option_keys& confirmed_defaults = {});
DynamicPrintConfig prepare_revert(const Context& current, const Transaction& transaction);
// A modifier's settings after applying `settings` (key: value, null removes a
// key) to `current`. Only per-region keys, excluding protected defaults when guided;
// validated over the object's settings.
DynamicPrintConfig prepare_modifier_settings(const DynamicPrintConfig& object_settings,
                                             const DynamicPrintConfig& current,
                                             const nlohmann::json&     settings,
                                             bool                      print_guidance = true);
// How the slicer treats a per-region setting where a modifier cuts through solid
// material. Regions that differ in a wall-splitting setting get walls of their
// own, so the walls are split along the cut (Layer::is_perimeter_compatible).
// Regions that do not differ in one build their walls together and print them
// all with one region's values: a shared-wall setting then applies to the whole
// layer or to nothing, whatever the modifier holds.
bool splits_walls(const std::string& key);
bool shares_walls(const std::string& key);

// The settings of one scope that differ from the preset they started from,
// for a second look when a print went wrong: the failures the experts traced
// to one mis-set value were of this kind. `far` marks a number at least twice
// or at most half the preset's; those come first, and at most `limit` are listed.
nlohmann::json changed_from_preset(const DynamicPrintConfig& current, const DynamicPrintConfig& preset, Scope scope, size_t limit = 20);
// A filament's nozzle temperatures against the range its preset recommends;
// null when the preset gives no range.
nlohmann::json filament_temperature_check(const DynamicPrintConfig& filament);

} // namespace AIPrintAssistant
} // namespace Slic3r

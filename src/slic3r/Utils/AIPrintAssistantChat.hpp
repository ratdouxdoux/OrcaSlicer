#pragma once

#include <optional>
#include <vector>
#include <map>
#include <set>
#include <stdexcept>
#include "AIPrintAssistantProvider.hpp"

namespace Slic3r::AIPrintAssistant {
namespace Permissions { struct Policy; }

struct ChatToolCall
{
    std::string    id;
    std::string    name;
    nlohmann::json arguments;
};

// Both catalogs are immutable and use tools/list shape. Chat discovery and
// direct calls share the provider-safe contracts, including the repair rules.
const nlohmann::json& shared_tool_registry(bool print_guidance = true);
const nlohmann::json& chat_tool_registry(bool print_guidance = true);
bool is_workspace_tool(const std::string& name);
bool is_model_alias(const std::string& name);
// A caller-owned snapshot for exporting the MCP catalog.
nlohmann::json mcp_tool_definitions();

nlohmann::json chat_user_message(Provider provider, const std::string& text, const std::vector<ImageInput>& images = {});
bool design_vision(Provider provider, const std::string& model, const std::string& preference);
// Which language to reply in, said outright on every turn so the model does not
// have to guess: the script the user wrote in, and the application's language
// (its locale code, such as en_US or zh_CN) when the message cannot tell.
std::string    reply_language_rule(const std::string& text, const std::string& app_language);
// model_context_id is the id for this turn's model edits, read with the plate inventory: the
// model does not have to ask for one before its first edit, or take a settings id for it.
nlohmann::json chat_turn_message(Provider                       provider,
                                 const std::string&             text,
                                 const std::vector<ImageInput>& images,
                                 const Context*                 context,
                                 const nlohmann::json&          plate_context    = nlohmann::json::object(),
                                 const std::string&             app_language     = {},
                                 const std::string&             model_context_id = {});
// Images accompany the result only for Anthropic; chat-completions tool messages carry text.
nlohmann::json chat_tool_result(Provider                       provider,
                                const ChatToolCall&            call,
                                const nlohmann::json&          result,
                                bool                           error  = false,
                                const std::vector<ImageInput>& images = {});
std::string design_effort(Provider provider, const std::string& model, const std::string& prompt, bool repair = false);
std::string design_followup_effort(Provider provider, const std::string& model);
bool rejected_design_options(unsigned status, const std::string& error);
enum class DesignToolMode { Normal, Create, Created, Specification, Repair, Exhausted };
// For a fresh text turn only. Existing designs and mixed tasks need the complete toolset.
bool focused_design_turn(Provider provider, const std::string& model, const std::string& text, const nlohmann::json& plate);
// Present only for an unambiguous creation request on a fresh, empty plate.
// No tool arguments, object IDs or measurement declarations come from the reply.
struct SourcePlan
{
    std::string prompt;
    std::string component;
    std::vector<std::string> parts;
};
std::optional<SourcePlan> source_plan(Provider provider, const std::string& model, const std::string& prompt,
                                      const nlohmann::json& plate);
std::string make_source_request(Provider provider, const std::string& model, const SourcePlan& plan,
                                const std::string& effort, bool extend_reasoning = false);
ChatToolCall source_call(const SourcePlan& plan, nlohmann::json& completed_response);
std::string make_chat_request(Provider provider, const std::string& model, const nlohmann::json& history,
                              const std::string& effort = {}, DesignToolMode mode = DesignToolMode::Normal,
                              bool recover_tool_call = false, bool extend_reasoning = false,
                              const Permissions::Policy* permissions = nullptr);
std::string    read_tool_object_id(const ChatToolCall& call);

// What get_print_context has told the model in one conversation, for each target (edit scope
// and object). A target's first result is complete, some 24 KiB of values that are sent again
// with every later call. A later result for the same target gives only the settings whose
// values changed since the last one: the rest is still in the conversation.
class GivenSettings
{
public:
    // Compare the complete values before shortening them for the conversation.
    nlohmann::json since_last(nlohmann::json result);
    void           clear() { m_given.clear(); }

private:
    struct Given
    {
        nlohmann::json           values;   // every setting's value, editable or not
        std::vector<std::string> editable; // the keys of the editable ones
    };
    std::map<std::string, Given> m_given;
};

nlohmann::json run_read_tool(const Context& context, const ChatToolCall& call, GivenSettings* given = nullptr);

// request_edit_scope: the assistant asks to switch the user's edit scope. The
// panel shows the reason and switches only after the user confirms.
struct ScopeRequest
{
    Scope       scope = Scope::Object;
    std::string reason;
};
ScopeRequest parse_scope_request(const nlohmann::json& arguments);

// ask_user: one decision put to the user as buttons.
struct UserOption
{
    std::string label, gain, cost;
    // The features of the object this option is about, by their ids in get_model_features: the
    // app marks them on the model, so the user sees which surface an option means.
    std::vector<std::string> feature_ids;
    // The settings this option is about, by key: the option gets a button for each that shows
    // where the setting is.
    std::vector<std::string> setting_keys;
};
struct UserQuestion
{
    std::string             question;
    std::vector<UserOption> options; // two to four
    std::string             object_id; // the object the options' features belong to; empty when none names any
};
// Throws unless the arguments are a question with two to four distinct options.
UserQuestion parse_user_question(const nlohmann::json& arguments);

// show_in_app: steps that each point at something in the application's window and say in a
// sentence what it is or what to do there. The app shows them as a card to click through.
struct GuideStep
{
    std::string kind;      // setting, tool, view or place, or note for a step that points at nothing
    std::string id;        // a setting's key, or a name from app_guide_targets; empty for a note
    std::string object_id; // a setting on this object's own settings; empty for the preset's
    std::string text;
};
struct Guide
{
    std::string            title;
    std::vector<GuideStep> steps; // one to eight
};
// What can be pointed at besides settings: for each kind, its names with what each is.
const nlohmann::json& app_guide_targets();
// Throws unless the arguments are a title and one to eight steps with known kinds and, for
// tools, views and places, known names. Setting keys are checked where they are shown.
Guide parse_guide(const nlohmann::json& arguments);

// A streamed reply wraps every token in its own event of up to about 250 bytes,
// so a 64,000-token reply with its reasoning needs about 16 MB.
inline constexpr size_t MAX_CHAT_RESPONSE_BYTES = 32 * 1024 * 1024;
// The most answers the model may give for one message, so that a model going round in circles
// cannot keep spending the user's credits. Building eight parts and placing and colouring them
// one call at a time took 36 tool calls, so the limit leaves room for that twice over.
inline constexpr int MAX_ROUNDS_PER_MESSAGE = 64;
// The most tool calls one answer may hold; the prompt asks for independent calls together.
inline constexpr size_t MAX_TOOL_CALLS_PER_ANSWER = 16;

// An error event inside a streamed response. retryable marks a busy or
// overloaded provider, as retryable_stream_error decides.
class StreamError : public std::runtime_error
{
public:
    StreamError(const std::string& message, bool retryable) : std::runtime_error(message), retryable(retryable) {}
    bool retryable;
};

// A completed response wrote tool markup into assistant text instead of making
// a native call. The caller may ask for a fresh response against the same history.
class MalformedToolMarkup : public std::runtime_error
{
public:
    MalformedToolMarkup() : std::runtime_error("The provider returned tool markup as text. No tools were run.") {}
};

// Incremental SSE decoder. Tool arguments are available only after a verified
// terminal event and successful HTTP completion, never from partial JSON.
class ChatStream
{
public:
    explicit ChatStream(Provider provider, const std::string& api_key = {}) : m_provider(provider), m_api_key(api_key) {}
    Provider                  provider() const { return m_provider; }
    void                      feed(const std::string& bytes);
    void                      finish() const;
    const std::string&        text() const { return m_text; }
    const nlohmann::json&     usage() const { return m_usage; }
    bool                      thinking() const { return m_thinking; }
    bool                      reasoning_limit_only() const;
    std::vector<std::string>  active_tools() const;
    std::vector<ChatToolCall> tool_calls() const;
    nlohmann::json            assistant_message() const;

private:
    void                          event(const std::string& data);
    void                          append_chat_text(const std::string& delta);
    Provider                      m_provider;
    std::string                   m_api_key;
    std::string                   m_line, m_event, m_text, m_stop;
    std::string                   m_marker;
    size_t                        m_text_line_start = 0;
    char                          m_code_fence = 0;
    bool                          m_tool_markup = false;
    size_t                        m_bytes = 0;
    bool                          m_done = false, m_thinking = false;
    std::map<int, nlohmann::json> m_blocks;
    std::set<int>                 m_open_blocks;
    bool                          m_started = false;
    std::map<int, nlohmann::json> m_reasoning;
    std::string                   m_reasoning_content;
    nlohmann::json                m_usage = nlohmann::json::object();
};

// One corrective request per user message, shared by malformed tool markup
// and a verified reasoning-only cutoff. Transport retries do not reset it.
class ChatRecovery
{
public:
    bool try_reasoning_limit(const ChatStream& stream, const std::string& model, const std::string& effort);
    bool try_tool_markup();
    void accepted(const std::vector<ChatToolCall>& calls);
    // Only the matching private draft may restore eligibility after a rejection.
    void rejected_private_draft(const std::string& call_id, const nlohmann::json& result);
    bool extended_reasoning() const { return m_state == State::ReasoningLimit; }
    bool correct_tool_markup() const { return m_state == State::ToolMarkup; }

private:
    enum class State { Available, ReasoningLimit, ToolMarkup, Spent };
    State m_state = State::Available;
    bool m_only_reads = true;
    std::string m_private_call;
};
} // namespace Slic3r::AIPrintAssistant

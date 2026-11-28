#pragma once

#include <map>
#include <set>
#include <stdexcept>
#include "AIPrintAssistantProvider.hpp"

namespace Slic3r::AIPrintAssistant {
struct ChatToolCall
{
    std::string    id;
    std::string    name;
    nlohmann::json arguments;
};

nlohmann::json chat_user_message(Provider provider, const std::string& text, const std::vector<ImageInput>& images = {});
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
std::string    make_chat_request(Provider provider, const std::string& model, const nlohmann::json& history);
nlohmann::json run_read_tool(const Context& context, const ChatToolCall& call);
std::string    read_tool_object_id(const ChatToolCall& call);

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

// An error event inside a streamed response. retryable marks a busy or
// overloaded provider, as retryable_stream_error decides.
class StreamError : public std::runtime_error
{
public:
    StreamError(const std::string& message, bool retryable) : std::runtime_error(message), retryable(retryable) {}
    bool retryable;
};

// Incremental SSE decoder. Tool arguments are available only after a verified
// terminal event and successful HTTP completion, never from partial JSON.
class ChatStream
{
public:
    explicit ChatStream(Provider provider, const std::string& api_key = {}) : m_provider(provider), m_api_key(api_key) {}
    void                      feed(const std::string& bytes);
    void                      finish() const;
    const std::string&        text() const { return m_text; }
    bool                      thinking() const { return m_thinking; }
    std::vector<std::string>  active_tools() const;
    std::vector<ChatToolCall> tool_calls() const;
    nlohmann::json            assistant_message() const;

private:
    void                          event(const std::string& data);
    Provider                      m_provider;
    std::string                   m_api_key;
    std::string                   m_line, m_event, m_text, m_stop;
    size_t                        m_bytes = 0;
    bool                          m_done = false, m_thinking = false;
    std::map<int, nlohmann::json> m_blocks;
    std::set<int>                 m_open_blocks;
    bool                          m_started = false;
    std::map<int, nlohmann::json> m_reasoning;
    std::string                   m_reasoning_content;
};
} // namespace Slic3r::AIPrintAssistant

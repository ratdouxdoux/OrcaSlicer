#pragma once

#include <functional>
#include <string>
class wxWindow;

namespace Slic3r::GUI {
class Plater;
wxWindow* create_ai_print_assistant(wxWindow* parent, Plater* plater, std::function<void()> close);
// Runs a conversation from a script file and writes a record of it, for testing the assistant
// without a person at the keyboard. The file's format is described at the panel's run_script.
void      run_ai_print_assistant_script(wxWindow* panel, const std::string& path);
void      suspend_ai_print_assistant(wxWindow* panel);
void      update_ai_print_assistant_theme(wxWindow* panel);
} // namespace Slic3r::GUI

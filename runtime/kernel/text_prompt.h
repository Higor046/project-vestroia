#pragma once
#include <string>

namespace rt
{
    // Shows a small modal text box (stand-in for the Xbox on-screen keyboard). Returns false when
    // the user cancels; `text` holds the initial value and receives the answer.
    bool PromptText(const std::wstring& title, const std::wstring& description, std::wstring& text, size_t maxLength);
}

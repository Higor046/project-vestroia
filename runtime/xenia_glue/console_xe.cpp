// Replacements for xenia/base/console_win.cc (not built: it belongs to Xenia's app entry point).
namespace xe
{
    bool has_console_attached() { return false; }
    void AttachConsole() {}
}

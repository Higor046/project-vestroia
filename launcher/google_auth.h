// "Sign in with Google" for the launcher: the system browser, an answer on 127.0.0.1 and PKCE
// (https://developers.google.com/identity/protocols/oauth2/native-app). Only the permission drive.file is asked for:
// the launcher sees the files it created and nothing else in the player's Drive.
// The sign-in stays encrypted by Windows for this user (DPAPI) in %LOCALAPPDATA%\ProjectVestroia\google.dat, never in
// the game folder, a log or a problem report. Started by RecompLauncher (RECOMPLAUNCHER_DATA set), the file goes in that
// data folder instead, which the launcher moves with the game (launcher/recomp.h).
//
// Tests (tools\scripts\test\cloud_test.py): VESTROIA_CLOUD_TEST=http://127.0.0.1:<port> replaces every Google address;
// VESTROIA_CLOUD_TEST_DIR holds the sign-in file, and the address for the browser goes to <dir>\browser.txt.
#pragma once
#include <string>

namespace vestroia::google
{
    bool Available(); // this launcher was built with a Google client ID
    bool SignedIn();
    std::string Account(); // e-mail of the signed-in account, for the screen only

    enum class Login { Idle, Waiting, Done, Failed, Cancelled };
    void LoginAsync();
    void CancelLogin();
    Login LoginState(std::string* error = nullptr); // Done / Failed / Cancelled are reported once
    Login LoginNow();                               // same, without taking the report
    void SignOut(); // forgets the sign-in on this PC only

    enum class Token { Ok, SignedOut, Offline, Failed };
    // Token for the API; `renew` asks for a new one (the API refused the last).
    Token AccessToken(std::string& token, bool renew, std::string& error);

    std::string ApiUrl(const std::string& path);    // "/drive/v3/..." -> full address
    const char* PermissionsUrl();                   // Google's page where the player can take the permission back
    bool Testing();
}

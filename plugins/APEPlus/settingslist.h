#pragma once
// APE+ settings on the host's Settings panel.
namespace ba::settingslist
{
    void Register();
    int  Changed(const char* section, const char* key, const char* value, const char* (*command)(const char*));
}

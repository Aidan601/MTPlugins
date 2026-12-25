// CameraDofExample: depth of field in Radiant's 3D view through the host (SetCameraDofPreview), no Direct3D code in the plugin.
// A pane with the three lens values of an XCam, a switch, "Focus on selection" and the status. Menu "DOF Example".
#define MODTOOLS_PLUGIN_IMPL
#include "modtools_plugin.hpp"
#include <windows.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace
{
    ModToolsPane   g_pane = nullptr;
    ModToolsWidget g_enable = nullptr, g_noNear = nullptr, g_full = nullptr, g_focal = nullptr, g_focus = nullptr, g_fstop = nullptr, g_status = nullptr;
    ModToolsCameraDofPreview g_sent = {};
    int g_shownStatus = -1;

    const char* StatusText(int s)
    {
        switch (s)
        {
        case MODTOOLS_CAMERA_DOF_OFF:         return "Off";
        case MODTOOLS_CAMERA_DOF_WAITING:     return "Waiting for a camera frame";
        case MODTOOLS_CAMERA_DOF_ACTIVE:      return "Active";
        case MODTOOLS_CAMERA_DOF_UNSUPPORTED: return "Not supported by this Radiant";
        case MODTOOLS_CAMERA_DOF_FAILED:      return "Failed, see RadiantPlugins.log";
        case MODTOOLS_CAMERA_DOF_BUSY:        return "Another plugin's depth of field is shown";
        }
        return "?";
    }

    bool Available() { return rp::Has(&rp::host->CameraDofPreviewStatus) && rp::host->SetCameraDofPreview && rp::host->CameraDofPreviewStatus; }

    // Sends the request only when something changed. The host keeps its own copy.
    void Send(const ModToolsCameraDofPreview& r)
    {
        if (!Available() || !memcmp(&r, &g_sent, sizeof r)) return;
        g_sent = r;
        if (!rp::host->SetCameraDofPreview(rp::self, r.enabled ? &r : nullptr)) rp::Log("the lens values were refused");
        rp::host->RequestRedraw(rp::self, MODTOOLS_VIEW_3D);     // a still view draws only when asked
    }

    float Number(ModToolsWidget edit) { char t[64] = {}; rp::host->ui->EditText(edit, t, sizeof t); return float(atof(t)); }
    void  SetNumber(ModToolsWidget edit, float v) { char t[64]; snprintf(t, sizeof t, "%g", v); rp::host->ui->SetEditText(edit, t); }

    void FocusOnSelection(void*)
    {
        ModToolsCamParams cam{};
        ModToolsSelectedBrush picked{};
        if (!rp::host->LastCamParams(rp::self, &cam) || !rp::host->GetSelection(rp::self, &picked, 1)) return;
        // the focus plane is a plane: measure along the view direction, not straight to the object
        const float rad = 3.14159265f / 180.0f, pitch = cam.angles[0] * rad, yaw = cam.angles[1] * rad;
        const float forward[3] = { cosf(pitch) * cosf(yaw), cosf(pitch) * sinf(yaw), sinf(pitch) };
        float d = 0;
        for (int i = 0; i < 3; ++i) d += ((picked.mins[i] + picked.maxs[i]) * 0.5f - cam.origin[i]) * forward[i];
        if (d > 1) SetNumber(g_focus, d);
    }

    int OnLoad(void)
    {
        if (!Available()) { rp::Log("this host has no depth of field preview (it needs 1.3.0)"); return 0; }
        const ModToolsUiApi* ui = rp::host->ui;
        ModToolsWidget root = ui->Widget(nullptr), box = ui->VBox(root);
        ui->LayoutMargins(box, 8, 8, 8, 8);
        auto row = [&](const char* label, const char* value)
        {
            ui->BoxAddWidget(box, ui->Label(label, root), 0);
            ModToolsWidget edit = ui->LineEdit(value, root);
            ui->BoxAddWidget(box, edit, 0);
            return edit;
        };
        g_enable = ui->CheckBox("Depth of field in the 3D view", root);
        ui->BoxAddWidget(box, g_enable, 0);
        g_focal = row("Focal length in mm (flen)", "28");
        g_focus = row("Focus distance in units (fdist)", "100");
        g_fstop = row("F-stop (fstop)", "1.2");
        g_noNear = ui->CheckBox("No near blur", root);
        ui->BoxAddWidget(box, g_noNear, 0);
        g_full = ui->CheckBox("Full-screen strength", root);
        ui->BoxAddWidget(box, g_full, 0);
        ModToolsWidget button = ui->PushButton("Focus on selection", root);
        ui->BoxAddWidget(box, button, 0);
        rp::host->OnClicked(rp::self, button, FocusOnSelection, nullptr);
        g_status = ui->Label("Off", root);
        ui->BoxAddWidget(box, g_status, 0);
        ui->BoxAddStretch(box, 1);
        g_pane = rp::host->CreatePane(rp::self, "DOF Example", root, 260, 310);
        ModToolsWidget menu = rp::host->AddMenu(rp::self, "DOF Example");
        if (menu && g_pane) rp::host->AddMenuAction(rp::self, menu, rp::host->PaneToggleAction(rp::self, g_pane));
        return 1;
    }

    // The host clears the request on unload too. Doing it here is only good manners.
    void OnUnload(void) { if (Available()) rp::host->SetCameraDofPreview(rp::self, nullptr); }

    void OnTick(void)
    {
        static ULONGLONG next = 0;
        const ULONGLONG now = GetTickCount64();
        if (!g_pane || now < next) return;
        next = now + 30;
        ModToolsCameraDofPreview r{};
        r.size = sizeof r;
        r.enabled = rp::host->ui->IsChecked(g_enable);
        if (r.enabled)
        {
            r.focalLength = Number(g_focal); r.focusDistance = Number(g_focus); r.fStop = Number(g_fstop);
            if (rp::host->ui->IsChecked(g_noNear)) r.flags |= MODTOOLS_CAMERA_DOF_NO_NEAR_BLUR;
            if (rp::host->ui->IsChecked(g_full)) r.flags |= MODTOOLS_CAMERA_DOF_FULL_FRAME;
        }
        Send(r);
        const int status = rp::host->CameraDofPreviewStatus(rp::self);
        if (status != g_shownStatus) { g_shownStatus = status; rp::host->ui->SetLabelText(g_status, StatusText(status)); }
    }

    // a label on the overlay: it stays sharp
    void OnDraw(const ModToolsDrawContext* ctx)
    {
        if (ctx->view != 1 || !g_sent.enabled) return;
        char t[96]; snprintf(t, sizeof t, "%g mm  focus %g  f/%g", g_sent.focalLength, g_sent.focusDistance, g_sent.fStop);
        rp::host->DrawLabel(rp::self, 12.0f, 64.0f, t, 0xFFFFD040, 2.0f);
    }

    void OnSettings(void) { if (g_pane) rp::host->ShowPane(rp::self, g_pane, 1); }

    // test channel: "set <mm> <units> <fstop> [nonear] [full]", "off", "status", "selection", "crash"
    const char* OnCommand(const char* cmd)
    {
        static char reply[64];
        float mm, units, stop;
        if (sscanf_s(cmd, "set %f %f %f", &mm, &units, &stop) == 3)
        {
            SetNumber(g_focal, mm); SetNumber(g_focus, units); SetNumber(g_fstop, stop);
            rp::host->ui->SetChecked(g_noNear, strstr(cmd, "nonear") != nullptr);
            rp::host->ui->SetChecked(g_full, strstr(cmd, "full") != nullptr);
            rp::host->ui->SetChecked(g_enable, 1);
            return "set";
        }
        if (!strcmp(cmd, "off")) { rp::host->ui->SetChecked(g_enable, 0); return "off"; }
        if (!strcmp(cmd, "selection")) { FocusOnSelection(nullptr); snprintf(reply, sizeof reply, "focus %g", Number(g_focus)); return reply; }
        if (!strcmp(cmd, "status")) { snprintf(reply, sizeof reply, "%s", StatusText(rp::host->CameraDofPreviewStatus(rp::self))); return reply; }
        if (!strcmp(cmd, "crash")) { volatile int* p = nullptr; *p = 1; }
        return nullptr;
    }
}

extern "C" MODTOOLS_PLUGIN_EXPORT const ModToolsPluginApi* ModToolsPluginEntry(ModToolsPlugin* self, const ModToolsHostApi* host)
{
    rp::Bind(self, host);
    static ModToolsPluginApi api = {};
    api.size = sizeof api;
    api.apiVersion = MODTOOLS_PLUGIN_API_VERSION;
    api.name = "CameraDofExample";
    api.displayName = "DOF Example";
    api.version = "1.0.0";
    api.author = "you";
    api.description = "Example plugin: depth of field in Radiant's 3D view with a lens pane.";
    api.OnLoad = OnLoad;
    api.OnUnload = OnUnload;
    api.OnTick = OnTick;
    api.OnDraw = OnDraw;
    api.OnSettings = OnSettings;
    api.OnCommand = OnCommand;
    api.apps = MODTOOLS_APP_RADIANT;
    return &api;
}

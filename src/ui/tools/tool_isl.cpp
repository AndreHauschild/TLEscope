/*
 * tool_isl.cpp - ISL panel
 *
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <cstdint>

#include <algorithm>
#include <fstream>
#include <iostream>
#include <vector>

#include "core/astro.h"
#include "core/config.h"
#include "core/theme.h"
#include "data/storage.h"
#include "render/map_view.h"
#include "tools.h"
#include "tools_common.h"
#include "tools_registry.h"
#include "tools_settings.h"
#include "util/log.h"

#include "imgui.h"
#include "IconsFontAwesome6.h"
#include "raylib.h"
#include "raymath.h"
#include "rlgl.h"

#define DEBUG 0

/* persisted config keys */
#define ISL_KEY_MODE      "isl.mode"

/* label scope values for ISL_KEY_MODE */
#define ISL_MODE_SELECTED_ONLY 0  /* Sel: only the selected satellite gets a label */
#define ISL_MODE_ALL           1  /* All: every active satellite gets a label */
#define ISL_MODE_FAV           2  /* fav: only favorite satellites get a label */

/* Data structures
 *
 * TODO: make LinkPair and LinkEpoch private classes of LinkSchedule class
 *
 * */

class LinkPair
{
public:
    unsigned int norad1;
    unsigned int norad2;
    LinkPair() = default;
    LinkPair(unsigned int a, unsigned int b) : norad1(a), norad2(b) {}
};

class LinkEpoch
{
public:
    double epoch;
    std::vector<LinkPair> links;
    LinkEpoch() = default;
    explicit LinkEpoch(double e) : epoch(e) {}
};

/* Link schedule: a list of ISL links ordered by epoch */

class LinkSchedule
{
    public:

        /* Load link schedule file. Returns false on error; the schedule is
         * empty in that case. */
        bool read(const std::string &filename);

        /* Find the links for the given epoch using binary search.
         * Returns nullptr if the epoch is outside the schedule. */
        const LinkEpoch *find(double epoch) const;

        void clear() { epochs_.clear(); }
        bool empty() const { return epochs_.empty(); }
        std::size_t size() const { return epochs_.size(); }

        /* First/last epoch in the schedule (only valid if !empty()) */
        double firstEpoch() const { return epochs_.front().epoch; }
        double lastEpoch() const { return epochs_.back().epoch; }

    private:

        std::vector<LinkEpoch> epochs_;
};

bool LinkSchedule::read(const std::string &filename)
{
    std::ifstream file(filename);

    if (!file.is_open())
    {
        LOG_ERROR("Cannot open ISL schedule file: %s", filename.c_str());
        return false;
    }

    epochs_.clear();

    double       epoch;
    unsigned int numLinks;

    while (file >> epoch >> numLinks)
    {
        LinkEpoch entry;
        entry.epoch = epoch;
        entry.links.reserve(numLinks);

        for (unsigned int i = 0; i < numLinks; i++)
        {
            unsigned int norad1;
            unsigned int norad2;

            if (!(file >> norad1 >> norad2))
            {
                LOG_ERROR("cannot read link pair at epoch %9.3f", epoch);
                epochs_.clear();
                return false;
            }

            entry.links.push_back({norad1, norad2});
        }

        /* Make sure the input file is ordered by epoch. */
        if (!epochs_.empty() && epoch < epochs_.back().epoch)
        {
            LOG_ERROR("schedule is not sorted by epoch");
            epochs_.clear();
            return false;
        }

        epochs_.push_back(std::move(entry));
    }

    if (file.bad())
    {
        epochs_.clear();
        return false;
    }

    return true;
}

const LinkEpoch *LinkSchedule::find(double epoch) const
{
    if (epochs_.empty() || epoch < epochs_.front().epoch || epoch > epochs_.back().epoch)
        return nullptr;

    /* Tolerance (days) absorbs floating-point noise from the time slider: ~8.6 ms */
    constexpr double kEpochTol = 1e-7;

    /* First entry strictly after epoch (+tol); the range check above guarantees epoch >= front. */
    auto it = std::upper_bound(epochs_.begin(), epochs_.end(), epoch + kEpochTol,
            [](double e, const LinkEpoch &entry) { return e < entry.epoch; });

    return &*(it - 1);
}

/* true if the link has the satellite as one of its endpoints */
static bool LinkTouches(const LinkPair &link, const Satellite *sat)
{
    return sat && (link.norad1 == sat->norad_id_num || link.norad2 == sat->norad_id_num);
}

/* Link schedule object */

static LinkSchedule schedule;

/* File dialog object */

FileDialog file_dialog_isl;

/* Time step table: the combo labels and the slider step come from the same
 * source, so they can't get out of sync. */
static const char *kTimeStepLabels[] = { "1 sec", "5 sec", "15 sec", "30 sec", "1 min", "5 min", "15 min", "30 min", "1 hour" };
static const double kTimeStepSeconds[] = { 1.0, 5.0, 15.0, 30.0, 60.0, 300.0, 900.0, 1800.0, 3600.0 };
static constexpr int kNumTimeSteps = (int)IM_ARRAYSIZE(kTimeStepSeconds);

/* Get current step size */
double getStepSize(AppConfig *cfg)
{
    const int step_idx = std::clamp(ToolSettingGetInt(cfg, "isl.time_step", 4),
                                    0, kNumTimeSteps - 1);
    return kTimeStepSeconds[step_idx] / 86400.0; /* [days] */
}

#if DEBUG > 0
/* Check for Earth masking
 *
 * Vector3 sat1   : Position vector satellite 1  [km]
 * Vector3 sat2   : Position vector satellite 2  [km]
 * double  h_mask : masking height               [km]
 *
 */
bool earthMasking(const Vector3& sat1, const Vector3& sat2, const float h_mask=1000)
{

    /* LOS vector */
    const Vector3 d = Vector3Subtract(sat2,sat1);
    const float los2 = Vector3DotProduct(d,d);

    /* Parameter t of the closest point on the infinite line
     * sat1 + t * (sat2 - sat1) to the Earth's center.
     */
    const float t = -Vector3DotProduct(sat1,d) / los2;

    /* Closest point must be between sat1 and sat2 */
    if (t <= 0.0f || t >= 1.0f)
        return false;

    /*  Closest point on LOS */
    const Vector3 p = Vector3Add(sat1,Vector3Scale(d,t));

    const float distance2 = Vector3DotProduct(p,p);

    const float distanceMin = (EARTH_RADIUS_KM + h_mask);

    /* Earth intersects the LOS */
    return distance2 < distanceMin * distanceMin;

}

bool earthMaskingOld(const Vector3& sat1, const Vector3& sat2, const float h_mask=1000)
{
    /* LOS vector */

    const float dx = sat2.x - sat1.x;
    const float dy = sat2.y - sat1.y;
    const float dz = sat2.z - sat1.z;

    const float los2 = dx * dx + dy * dy + dz * dz;

    /* Parameter t of the closest point on the infinite line
     * sat1 + t * (sat2 - sat1) to the Earth's center.
     */
    const float t = -(sat1.x * dx + sat1.y * dy + sat1.z * dz) / los2;

    /* Closest point must be between sat1 and sat2 */
    if (t <= 0.0f || t >= 1.0f)
        return false;

    /*  Closest point on LOS */
    const float x = sat1.x + t * dx;
    const float y = sat1.y + t * dy;
    const float z = sat1.z + t * dz;

    const float distance2 = x * x + y * y + z * z;

    const float distanceMin = (EARTH_RADIUS_KM + h_mask);

    /* Earth intersects the LOS */
    return distance2 < distanceMin * distanceMin;
}


/* Angle between two vectors */
float angleBetween(const Vector3& a, const Vector3& b)
{
    Vector3 c = Vector3CrossProduct(a,b);
    return std::atan2(Vector3Length(c), Vector3DotProduct(a,b));  // radians
}
#endif

/* Draw the tool panel */

void DrawPanelIsl(UIContext *ctx, AppConfig *cfg)
{
    (void)ctx;

    ImGui::PushTextWrapPos(0.0f);

    /* fixed icon width so all checkboxes align vertically */
    const float icon_w = 24.0f;
    const float avail_w = ImGui::GetContentRegionAvail().x;

    /*
     * Macros for widgets
     */

    /* checkbox */
    auto DrawIslCheckbox = [&](const char *label, bool *value, const char *icon, const char *tooltip) {
        ImGui::PushStyleColor(ImGuiCol_Text, ThemeColor(*value ? g_theme.ui.accent : g_theme.ui.text_dim));
        ImU32 col = ImGui::GetColorU32(ImGuiCol_Text);
        /* center the icon within a fixed-width cell so all rows align */
        ImVec2 icon_sz = ImGui::CalcTextSize(icon);
        ImVec2 pos = ImGui::GetCursorScreenPos();
        ImGui::GetWindowDrawList()->AddText(ImVec2(pos.x + (icon_w - icon_sz.x) * 0.5f, pos.y), col, icon);
        ImGui::PopStyleColor();
        ImGui::Dummy(ImVec2(icon_w, ImGui::GetFrameHeight()));
        ImGui::SameLine();
        ImGui::Checkbox(label, value);
        if (tooltip && ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", tooltip);
    };

    /* right-aligned combo box, disabled while the master toggle is off */
    auto DrawIslCombo = [&](const char *combo_id, const char *key, int default_mode,
                            const char *tooltip, bool enabled) {
        const float combo_w = 74.0f;
        ImGui::BeginDisabled(!enabled);
        ImGui::SameLine(ImGui::GetContentRegionAvail().x - combo_w*0.8);
        ImGui::SetNextItemWidth(combo_w);
        int mode = ToolSettingGetInt(cfg, key, default_mode);
        if (ImGui::Combo(combo_id, &mode, kTimeStepLabels, kNumTimeSteps))
            ToolSettingSetInt(cfg, key, mode);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", tooltip);
        ImGui::EndDisabled();
    };

    /* right-aligned Sel/All/Fav scope combo, disabled while the master toggle is off */
    auto DrawScopeCombo = [&](const char *combo_id, const char *key, int default_mode,
                              const char *tooltip, bool enabled) {
        const float combo_w = 74.0f;
        ImGui::BeginDisabled(!enabled);
        ImGui::SameLine(ImGui::GetContentRegionAvail().x - combo_w);
        ImGui::SetNextItemWidth(combo_w);
        int mode = ToolSettingGetInt(cfg, key, default_mode);
        const char *modes[] = { "Sel", "All", "Fav" };
        if (ImGui::Combo(combo_id, &mode, modes, 3))
            ToolSettingSetInt(cfg, key, mode);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", tooltip);
        ImGui::EndDisabled();
    };

    /*
     * Checkbox for ISL connections
     */

    bool showIsl = ToolSettingGetBool(cfg, "isl.enabled", false);
    bool prev = showIsl;
    DrawIslCheckbox("Show Links", &showIsl, ICON_FA_ARROW_RIGHT_ARROW_LEFT,
                    "Show ISL connections based on a scheduler file");
    if (showIsl!=prev)
        ToolSettingSetBool(cfg, "isl.enabled", showIsl);
    DrawScopeCombo("##label_mode", ISL_KEY_MODE, ISL_MODE_ALL,
                   "Sel: links of the selected satellite (hovering a satellite previews its links); All: links for all active satellites; Fav: links for favorite satellites",
                   showIsl);

    /*
     * ISL scheduler file selection
     */

    /* ISL schedule filename */

    static char islFileName[512] = ""; /* static preserves last value */

    ImGui::Separator();
    ImGui::TextColored(ThemeColor(g_theme.ui.accent), "%s Scheduler File",
                       ICON_FA_LIST);

    const float wrap_w = avail_w - icon_w - ImGui::GetStyle().ItemSpacing.x;

    ImGui::BeginChild("##file_name", ImVec2(wrap_w, 0),
                      ImGuiChildFlags_AutoResizeY, ImGuiWindowFlags_NoScrollbar);
    ImGui::PushTextWrapPos(0.0f);   /* 0 = wrap at the child's right edge */
    ImGui::TextColored(ThemeColor(g_theme.ui.text_dim), "%s",
                       islFileName[0] ? islFileName : "no file loaded");
    ImGui::PopTextWrapPos();
    ImGui::EndChild();

    ImGui::SameLine();
    if (ImGui::Button(ICON_FA_FOLDER "##select_scheduler_file",ImVec2(icon_w, icon_w)))
    {
        const std::vector<std::string> filter = { "Text Files", "*.txt", "All Files", "*" };
        file_dialog_isl.open("Open ISL schedule",
                             ToolSettingGetString(cfg, "isl.schedulerFile", ""),
                             filter);
        LOG_INFO("Open scheduler file %s",ToolSettingGetString(cfg, "isl.schedulerFile", ""));
    }
    if (file_dialog_isl.isOpen() && file_dialog_isl.draw())
    {
        /* update string for text field */
        std::snprintf(islFileName, sizeof(islFileName), "%s", file_dialog_isl.fileName().c_str());

        /* load scheduler data and jump to first epoch */
        if (schedule.read(file_dialog_isl.fileName()) && !schedule.empty())
        {
            *ctx->time_multiplier = 0.0;
            *ctx->current_epoch = schedule.firstEpoch();
            /* save last filename */
            ToolSettingSetString(cfg, "isl.schedulerFile", file_dialog_isl.fileName().c_str());
        }
    }
    ImGui::Separator();

    /*
     * Time control
     */

    ImGui::TextColored(ThemeColor(g_theme.ui.accent), "%s Time Controls",
                       ICON_FA_USER_CLOCK);

    ImGui::AlignTextToFramePadding();
    ImGui::Text("%s", ctx->datetime_str);

    DrawIslCombo("##time_step", "isl.time_step", 4,
                 "Select step size for time slider", !schedule.empty());

    ImGui::BeginDisabled(schedule.empty());
    if (ImGui::Button(ICON_FA_CIRCLE_ARROW_LEFT "##step_back",ImVec2(icon_w, icon_w)))
    {
        /* Min, max and current epochs */
        const double e_min = schedule.firstEpoch();
        const double e_max = schedule.lastEpoch();
        const double e     = *ctx->current_epoch;

        /* Current step size */
        const double step = getStepSize(cfg);

        *ctx->time_multiplier = 0.0;
        *ctx->current_epoch = std::clamp(e-step, e_min, e_max);
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Move one time step backwards");
    ImGui::EndDisabled();
    ImGui::SameLine();

    ImGui::SetNextItemWidth(avail_w - 2*icon_w - ImGui::GetStyle().ItemSpacing.x);
    if (schedule.empty()) {
        ImGui::BeginDisabled();
        unsigned int zero = 0, lo = 0, hi = 86400;
        ImGui::SliderScalar("##time_control", ImGuiDataType_U32, &zero, &lo, &hi, "n/a");
        ImGui::EndDisabled();
    }
    else
    {
        /* Min, max and current epochs */
        const double e_min = schedule.firstEpoch();
        const double e_max = schedule.lastEpoch();
        const double e     = *ctx->current_epoch;

        /* Current step size */
        const double step = getStepSize(cfg);

        /* Slider works on an integer step index.
         * The small epsilon avoids an extra step from floating-point noise.
         * Using max(1.0, ...) protects against a case where v_max - v_min is zero. */
        unsigned int n_min = 0;
        unsigned int n_max = (unsigned int)std::max(1.0, std::ceil((e_max - e_min) / step - 1e-9));
        unsigned int n     = std::clamp((unsigned int)std::round((e - e_min) / step), n_min, n_max);

        if (ImGui::SliderScalar("##time_control", ImGuiDataType_U32,
                                &n, &n_min, &n_max, " ", ImGuiSliderFlags_NoInput))
        {
            /* Clamp so the last step lands exactly on last epoch */
            *ctx->time_multiplier = 0.0;
            *ctx->current_epoch = std::min(e_min + (double)n * step, e_max);
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Select epoch");
    }
    ImGui::SameLine();

    ImGui::BeginDisabled(schedule.empty());
    if (ImGui::Button(ICON_FA_CIRCLE_ARROW_RIGHT "##jump_last_epoch",ImVec2(icon_w, icon_w)))
    {
        /* Min, max and current epochs */
        const double e_min = schedule.firstEpoch();
        const double e_max = schedule.lastEpoch();
        const double e     = *ctx->current_epoch;

        /* Current step size */
        const double step = getStepSize(cfg);

        *ctx->time_multiplier = 0.0;
        *ctx->current_epoch = std::clamp(e+step, e_min, e_max);
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Jump to last scheduler epoch");
    ImGui::EndDisabled();
    ImGui::Separator();

}

/* Draw scene overlay */

void DrawSceneIsl(SceneContext *sctx, AppConfig *cfg)
{

    if (ToolSettingGetBool(cfg, "isl.enabled", false))
    {
        /* Get link display mode */
        int mode = ToolSettingGetInt(cfg, ISL_KEY_MODE, ISL_MODE_ALL);

        /* hovered satellite (only if it differs from the selected one) */
        const Satellite *hovered = (sctx->active_sat && sctx->active_sat != sctx->selected_sat)
                                   ? sctx->active_sat : nullptr;

        const LinkEpoch* isls = schedule.find(sctx->current_epoch);
        if (isls) {
            for (int i = 0; i<isls->links.size(); i++)
            {

                Vector3 pos3d1 = Vector3Zeros;
                Vector3 pos3d2 = Vector3Zeros;

                for (int j=0; j<sat_count; j++)
                {
                    /* Do not show links to disabled satellites */
                    if (!satellites[j].is_active)
                        continue;

                    /* Show only links from selected or hovered satellite */
                    if (mode == ISL_MODE_SELECTED_ONLY && \
                        (!LinkTouches(isls->links[i], sctx->selected_sat) && \
                         !LinkTouches(isls->links[i], hovered)))
                        continue;

                    /* Show only links from favorite satellite */
                    if (mode == ISL_MODE_FAV && \
                        ((!IsFavorite(isls->links[i].norad1) && !IsFavorite(isls->links[i].norad2)) || \
                        (isls->links[i].norad1 != satellites[j].norad_id_num && \
                         isls->links[i].norad2 != satellites[j].norad_id_num)))
                        continue;

                    if (isls->links[i].norad1 == satellites[j].norad_id_num)
                        pos3d1 = Vector3Scale(satellites[j].current_pos, 1.0f / DRAW_SCALE);
                    if (isls->links[i].norad2 == satellites[j].norad_id_num)
                        pos3d2 = Vector3Scale(satellites[j].current_pos, 1.0f / DRAW_SCALE);
                }

                if (Vector3Length(pos3d1)<1 || Vector3Length(pos3d2)<1)
                    continue;

                if (sctx->is_2d_view)
                {
                    float x1, y1, x2, y2;
                    get_map_coordinates(pos3d1, sctx->gmst_deg,
                                        sctx->earth_rotation_offset, sctx->map_w, sctx->map_h,
                                        &x1, &y1);
                    get_map_coordinates(pos3d2, sctx->gmst_deg,
                                        sctx->earth_rotation_offset, sctx->map_w, sctx->map_h,
                                        &x2, &y2);

                    /* take the short way across the map seam */
                    if (x2 - x1 > sctx->map_w * 0.5f)
                        x2 -= sctx->map_w;
                    else if (x1 - x2 > sctx->map_w * 0.5f)
                        x2 += sctx->map_w;

                    int first_copy = 0, last_copy = 0;
                    MapVisibleCopyRange(*sctx->camera2d, sctx->map_w, &first_copy, &last_copy);

                    const float thickness = 1.0f / sctx->camera2d->zoom;
                    for (int k = first_copy - 1; k <= last_copy + 1; k++)
                    {
                        const float x_off = k * sctx->map_w;
                        DrawLineEx((Vector2){x1 + x_off, y1},
                                   (Vector2){x2 + x_off, y2},
                                   thickness, RED);
                    }
                }
                else
                {
                    /* Draw ISL connections with depth test and depth mask enabled */
                    rlDrawRenderBatchActive();
                    DrawLine3D(pos3d1, pos3d2, ApplyAlpha(RED, 1.0f));
                    rlDrawRenderBatchActive();
                }
            }
        }
    }

#if DEBUG > 0
    if (!sctx->is_2d_view && sctx->active_sat && sctx->active_sat->is_active)
    {
        for (int i = 0; i < sat_count; i++)
        {
            if (!satellites[i].is_active ||
                 satellites[i].norad_id_num==sctx->active_sat->norad_id_num)
                continue;

            /* Earth masking */
            if (earthMasking(sctx->active_sat->current_pos,satellites[i].current_pos))
                continue;

            Vector3 h_pos3d = Vector3Scale(satellites[i].current_pos, 1.0f / DRAW_SCALE);
            Vector3 s_pos3d = Vector3Scale(sctx->active_sat->current_pos, 1.0f / DRAW_SCALE);

            /* draw on top of the clouds / scattering / ground coverage
             * layers: flush the pending batch, then disable depth test so
             * those earlier-drawn shells do not occlude the line between
             * home and the satellite (the batch must be flushed while the
             * state is changed, otherwise the line is drawn later with
             * depth testing still enabled) */
            rlDrawRenderBatchActive();
            rlDisableDepthTest();
            rlDisableDepthMask();
            DrawLine3D(h_pos3d, s_pos3d, ApplyAlpha(RED, 0.6f));
            rlDrawRenderBatchActive();
            rlEnableDepthTest();
            rlEnableDepthMask();
        }
    }
#endif

}

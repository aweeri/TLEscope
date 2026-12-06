#include "tools.h"
#include "tools_common.h"
#include "tools_registry.h"
#include "ui/ui_layout.h"
#include "ui/imgui_theme.h"
#include "core/astro.h"
#include "core/theme.h"
#include "core/config.h"
#include "data/storage.h"
#include "data/ephem.h"
#include "util/log.h"

#include <cstdio>
#include <cstring>
#include <cctype>
#include <cmath>
#include <vector>

#include <raylib.h>

#include "imgui.h"
#include "IconsFontAwesome6.h"

/* -- Favorites star rendering ---------------------------------------------- */

static constexpr float kPi = 3.14159265358979323846f;

static void DrawStarHollow(ImDrawList *dl, ImVec2 c, float R, ImU32 col)
{
    float r = R * 0.382f;
    for (int k = 0; k < 10; k++)
    {
        float ang = -kPi / 2.0f + (float)k * kPi / 5.0f;
        float rad = (k % 2 == 0) ? R : r;
        dl->PathLineTo(ImVec2(c.x + cosf(ang) * rad, c.y + sinf(ang) * rad));
    }
    dl->PathStroke(col, ImDrawFlags_Closed, 1.5f);
}

static void DrawStarFilled(ImDrawList *dl, ImVec2 c, float R, ImU32 col)
{
    float r = R * 0.382f;
    for (int k = 0; k < 10; k++)
    {
        float ang = -kPi / 2.0f + (float)k * kPi / 5.0f;
        float rad = (k % 2 == 0) ? R : r;
        dl->PathLineTo(ImVec2(c.x + cosf(ang) * rad, c.y + sinf(ang) * rad));
    }
    dl->PathFillConcave(col);
}

// If a mission's window excludes the current time, warp to its start; the window
// re-entry logic then activates it. Inside the window activation is immediate.
static void SatMgrEphemSelectWarp(UIContext *ctx, Satellite *sat)
{
    if (!ctx || !SatIsEphem(sat))
        return;
    EphemMission *m = EphemGetById(sat->ephem_id);
    if (!m)
        return;

    const double now = ctx->current_epoch ? *ctx->current_epoch : 0.0;
    const double now_unix = get_unix_from_epoch(now);
    sat->is_active = true;

    /* inside the window: nothing to warp to, P3 keeps it active as-is */
    if (now_unix >= m->t0_unix && now_unix <= m->t1_unix)
        return;

    // a window can be years away, so exempt this jump from MAX_TIME_MULTIPLIER
    const double target = get_epoch_from_unix(m->t0_unix);
    *ctx->auto_warp_target = target;
    /* true seconds: packed subtraction is wrong across a year boundary */
    *ctx->auto_warp_initial_diff = epoch_delta_seconds(now, target);
    if (ctx->auto_warp_unbounded)
        *ctx->auto_warp_unbounded = true;
    *ctx->is_auto_warping = true;
}

void DrawPanelSatMgr(UIContext *ctx, AppConfig *cfg)
{
    (void)cfg;
    static char search_buf[64] = "";
    static bool active_only = false;
    bool search_active = (search_buf[0] != '\0');

    /* empty state - point the user at the data puller */
    if (sat_count == 0)
    {
        ToolsDrawBanner("No satellites loaded",
                        "Add a data source, then pull to populate this list.",
                        g_theme.ui.info);
        ImGui::Spacing();
        if (ImGui::SmallButton(ICON_FA_DATABASE " Open Data Sources"))
            LayoutOpenPanel(PANEL_DATA_SOURCES);
        return;
    }

    ImGui::PushTextWrapPos(0.0f);

    /* search box + icon buttons on the same line */
    float avail_w = ImGui::GetContentRegionAvail().x;
    float btn_w = ImGui::GetFrameHeight();
    ImGui::SetNextItemWidth(avail_w - btn_w * 3.0f - ImGui::GetStyle().ItemSpacing.x * 3.0f - 4.0f);
    ImGui::InputText("##sat_mgr_search", search_buf, sizeof(search_buf));
    ImGui::SameLine();

    /* Enable All (eye icon) */
    if (ImGui::Button(ICON_FA_EYE "##enable_all", ImVec2(btn_w, btn_w)))
    {
        for (int i = 0; i < sat_count; i++)
        {
            if ((!search_active || str_contains_ic(satellites[i].name, search_buf)) &&
                (!active_only || satellites[i].is_active))
                satellites[i].is_active = true;
        }
        SaveSatSelection(cfg);
        SaveAppConfig("settings.json", cfg);
    }
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Enable all visible satellites");
    ImGui::SameLine();

    /* Disable all (eye-slash icon) */
    if (ImGui::Button(ICON_FA_EYE_SLASH "##disable_all", ImVec2(btn_w, btn_w)))
    {
        for (int i = 0; i < sat_count; i++)
        {
            if ((!search_active || str_contains_ic(satellites[i].name, search_buf)) &&
                (!active_only || satellites[i].is_active))
                satellites[i].is_active = false;
        }
        SaveSatSelection(cfg);
        SaveAppConfig("settings.json", cfg);
    }
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Disable all visible satellites");
    ImGui::SameLine();

    /* Active-only filter (funnel icon) */
    ImGui::PushStyleColor(ImGuiCol_Text, active_only ? ThemeColor(g_theme.ui.accent) : ThemeColor(g_theme.ui.text_dim));
    if (ImGui::Button(ICON_FA_FILTER "##active_only", ImVec2(btn_w, btn_w)))
        active_only = !active_only;
    ImGui::PopStyleColor();
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Only show already active satellites");

    /* show count of displayed satellites */
    int displayed = 0;
    for (int i = 0; i < sat_count; i++)
    {
        if (satellites[i].name[0] == '\0' || satellites[i].norad_id[0] == '\0')
            continue;
        if (active_only && !satellites[i].is_active)
            continue;
        if (!search_active || str_contains_ic(satellites[i].name, search_buf))
            displayed++;
    }
    if (search_active || active_only)
    {
        ImGui::TextColored(ThemeColor(g_theme.ui.text_dim),
                           "%d / %d satellites", displayed, sat_count);
    }

    ImGui::Separator();

    /* cap the list at ~1/4 of the sidebar height so a huge catalogue doesn't take over the sidebar */
    float sidebar_h = ImGui::GetIO().DisplaySize.y - ImGui::GetFrameHeight();
    float max_list_h = sidebar_h * 0.25f;
    float row_h = 20.0f + ImGui::GetStyle().ItemSpacing.y;
    float content_h = displayed * row_h + ImGui::GetStyle().ItemSpacing.y;
    float avail_h = ImGui::GetContentRegionAvail().y;
    float list_h = fminf(fminf(content_h, max_list_h), avail_h);
    ImGui::BeginChild("##SatList", ImVec2(0.0f, list_h));

    /* display order: favorites first, insertion order within each group */
    std::vector<int> order;
    order.reserve(sat_count);
    for (int pass = 0; pass < 2; pass++)
    {
        for (int i = 0; i < sat_count; i++)
        {
            if (satellites[i].name[0] == '\0' || satellites[i].norad_id[0] == '\0')
                continue;
            if (active_only && !satellites[i].is_active)
                continue;
            if (search_active && !str_contains_ic(satellites[i].name, search_buf))
                continue;
            bool fav = IsFavorite(satellites[i].norad_id_num);
            if ((pass == 0 && fav) || (pass == 1 && !fav))
                order.push_back(i);
        }
    }

    const ImU32 dim = ImGui::GetColorU32(ThemeColor(g_theme.ui.text_dim));
    const ImU32 fav_yellow = ImGui::GetColorU32(ImVec4(1.0f, 0.85f, 0.1f, 1.0f));

    static uint32_t fav_ids[MAX_SATELLITES_HARD_CAP];
    int fav_count = GetFavoriteIds(fav_ids, MAX_SATELLITES_HARD_CAP);

    ImGuiListClipper clipper;
    clipper.Begin((int)order.size(), row_h);
    while (clipper.Step())
    {
        for (int oi = clipper.DisplayStart; oi < clipper.DisplayEnd; oi++)
        {
            int i = order[oi];
            bool active = satellites[i].is_active;
            bool fav = IsFavorite(satellites[i].norad_id_num);

            ImGui::PushID(i);

            bool selected = (*ctx->selected_sat == &satellites[i]);

            /* always show the favorite control so it is discoverable */
            ImVec2 p = ImGui::GetCursorScreenPos();
            ImVec2 frame = ImVec2(20.0f, 20.0f);
            ImVec2 star_center = ImVec2(p.x + frame.x * 0.5f, p.y + frame.y * 0.5f);

            ImDrawList *dl = ImGui::GetWindowDrawList();

            ImU32 fav_col = fav_yellow;
            if (fav)
            {
                for (int k = 0; k < fav_count; k++)
                {
                    if (satellites[i].norad_id_num == fav_ids[k])
                    {
                        Color c = g_theme.ground_tracks.palette[k % GROUND_TRACK_PALETTE_SIZE];
                        fav_col = IM_COL32(c.r, c.g, c.b, 255);
                        break;
                    }
                }
                DrawStarFilled(dl, star_center, 7.0f, fav_col);
            }
            else
            {
                DrawStarHollow(dl, star_center, 7.0f, dim);
            }

            ImGui::InvisibleButton("##fav", frame);
            if (ImGui::IsItemClicked(ImGuiMouseButton_Left))
            {
                bool now_fav = !fav;
                SetFavorite(satellites[i].norad_id_num, now_fav);
                SaveFavorites("favorites.json");
            }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip(fav ? "Remove from favorites" : "Add to favorites");
            ImGui::SameLine();

            /* checkbox for active state */
            if (ImGui::Checkbox("##active", &satellites[i].is_active))
            {
                /* activation of a mission outside its window warps to the mission start */
                if (satellites[i].is_active)
                    SatMgrEphemSelectWarp(ctx, &satellites[i]);
                /* persist the selection immediately so it survives a crash/kill */
                SaveSatSelection(cfg);
                SaveAppConfig("settings.json", cfg);
                LOG_INFO("Satellite %s: %s",
                         satellites[i].is_active ? "activated" : "deactivated",
                         satellites[i].name);
            }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip(satellites[i].is_active ? "Deactivate satellite"
                                                          : "Activate satellite");
            ImGui::SameLine();

            if (!active)
            {
                ImGui::PushStyleColor(ImGuiCol_Text, ThemeColor(g_theme.ui.text_dim));
            }

            char label[128];
            snprintf(label, sizeof(label), "%s##%d", satellites[i].name, i);

            float row_avail = ImGui::GetContentRegionAvail().x;
            ImVec2 selectable_size = ImVec2(row_avail, 20);
            if (ImGui::Selectable(label, selected,
                                  ImGuiSelectableFlags_None, selectable_size))
            {
                /* clicking the already-selected row toggles the selection off */
                if (*ctx->selected_sat == &satellites[i])
                {
                    *ctx->selected_sat = NULL;
                    LOG_DEBUG("Satellite deselected: %s", satellites[i].name);
                }
                else
                {
                    *ctx->selected_sat = &satellites[i];
                    LOG_INFO("Satellite selected: %s", satellites[i].name);
                    if (SatIsEphem(&satellites[i]))
                    {
                        SatMgrEphemSelectWarp(ctx, &satellites[i]);
                        SaveSatSelection(cfg);
                        SaveAppConfig("settings.json", cfg);
                    }
                }
            }
            if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
            {
                LayoutOpenPanel(PANEL_SAT_INFO);
            }

            // BROKEN TODO
            if (selected)
            {
                Color accent = g_theme.ui.accent;
                ImVec2 rect_min = ImGui::GetItemRectMin();
                ImVec2 rect_max = ImGui::GetItemRectMax();
                ImU32 accent_u32 = IM_COL32(accent.r, accent.g, accent.b, 255);

                /* right tab, flush to the row's right edge, full row height */
                dl->AddRectFilled(ImVec2(rect_max.x - UIPx(3.0f), rect_min.y),
                                  ImVec2(rect_max.x, rect_max.y), accent_u32);
            }

            // EPHEM chip: a small dim pill; missions render like any other row otherwise
            if (SatIsEphem(&satellites[i]))
            {
                static const char *kEphemChip = "EPHEM";
                ImVec2 rect_min = ImGui::GetItemRectMin();
                ImVec2 rect_max = ImGui::GetItemRectMax();
                ImVec2 tsz = ImGui::CalcTextSize(kEphemChip);
                float padx = UIPx(4.0f);
                float chip_w = tsz.x + padx * 2.0f;
                ImVec2 cmin(rect_max.x - UIPx(6.0f) - chip_w,
                            rect_min.y + (rect_max.y - rect_min.y - tsz.y) * 0.5f);
                ImVec2 cmax(cmin.x + chip_w, cmin.y + tsz.y);
                ImU32 chip_bg = ImGui::GetColorU32(ThemeColor(ThemeAlpha(g_theme.ui.text_dim, 0.18f)));
                ImU32 chip_fg = ImGui::GetColorU32(ThemeColor(g_theme.ui.info));
                dl->AddRectFilled(cmin, cmax, chip_bg, UIPx(3.0f));
                dl->AddText(ImVec2(cmin.x + padx, cmin.y), chip_fg, kEphemChip);
            }

            if (!active)
            {
                ImGui::PopStyleColor();
            }

            ImGui::PopID();
        }
    }

    /* drag-to-scroll: dragging on empty list space scrolls the list */
    if (ImGui::IsWindowHovered() &&
        ImGui::IsMouseDragging(ImGuiMouseButton_Left) &&
        !ImGui::IsAnyItemActive())
    {
        ImGui::SetScrollY(ImGui::GetScrollY() - ImGui::GetIO().MouseDelta.y);
    }

    ImGui::EndChild();

    ImGui::PopTextWrapPos();
}

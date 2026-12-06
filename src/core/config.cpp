#include "config.h"
#include "types.h"
#include "astro.h"
#include "theme.h"
#include "location.h"
#include "util/log.h"
#include "ui/tools/tools_settings.h"
#include "ui/tools/tools_common.h" /* ApplyLayerPreset (first-boot defaults) */
#include "ui/tools/tools_registry.h"
#include "io/rotator.h"
#include "data/curl_diagnostics.h"

#include <nlohmann/json.hpp>

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <filesystem>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

#include <raylib.h>

static void copy_str(char *dst, size_t dst_size, const std::string &src)
{
    snprintf(dst, dst_size, "%s", src.c_str());
}

static bool IsAbsolutePath(const char *name)
{
    if (name == NULL || name[0] == '\0')
        return false;
    if (name[0] == '/' || name[0] == '\\')
        return true;
    return isalpha((unsigned char)name[0]) && name[1] == ':' &&
           (name[2] == '/' || name[2] == '\\');
}

static std::string TrimTrailingSeparators(std::string path)
{
    while (!path.empty() && (path.back() == '/' || path.back() == '\\'))
        path.pop_back();
    return path;
}

static std::string WithTrailingSeparator(std::string path)
{
    if (path.empty())
        return path;
    if (path.back() != '/' && path.back() != '\\')
#ifdef _WIN32
        path += '\\';
#else
        path += '/';
#endif
    return path;
}

static std::string GetEnvPath(const char *name)
{
    const char *value = getenv(name);
    return (value && value[0]) ? std::string(value) : std::string();
}

static bool DirectoryWritable(const std::string &dir)
{
    std::string path = TrimTrailingSeparators(dir);
    const char *cpath = path.empty() ? "." : path.c_str();
#ifdef _WIN32
    return _access(cpath, 2) == 0;
#else
    return access(cpath, W_OK) == 0;
#endif
}

static std::string UserStateDir(void)
{
#ifdef _WIN32
    std::string dir = GetEnvPath("LOCALAPPDATA");
    if (dir.empty())
        dir = GetEnvPath("USERPROFILE");
    if (!dir.empty())
        return WithTrailingSeparator(dir + "\\TLEscope");
#elif defined(__APPLE__)
    std::string home = GetEnvPath("HOME");
    if (!home.empty() && IsAbsolutePath(home.c_str()))
        return WithTrailingSeparator(home + "/Library/Application Support/TLEscope");
#else
    std::string xdg = GetEnvPath("XDG_CONFIG_HOME");
    if (!xdg.empty() && IsAbsolutePath(xdg.c_str()))
        return WithTrailingSeparator(xdg + "/TLEscope");
    std::string home = GetEnvPath("HOME");
    if (!home.empty() && IsAbsolutePath(home.c_str()))
        return WithTrailingSeparator(home + "/.config/TLEscope");
#endif
    return std::string();
}

static std::string ExecutableStateDir(void)
{
    const char *dir = GetApplicationDirectory();
    return WithTrailingSeparator((dir && dir[0]) ? std::string(dir) : std::string("./"));
}

static std::string g_state_dir;
static bool g_state_dir_resolved = false;
static bool g_state_dir_private = false;

static void ResolveStateDir(void)
{
    if (g_state_dir_resolved)
        return;
    g_state_dir_resolved = true;

    std::string override_dir = GetEnvPath("TLESCOPE_CONFIG_DIR");
    if (!override_dir.empty() && IsAbsolutePath(override_dir.c_str()))
    {
        g_state_dir = WithTrailingSeparator(override_dir);
        return;
    }

    std::string exe_dir = ExecutableStateDir();
    if (DirectoryWritable(exe_dir))
    {
        g_state_dir = exe_dir;
        return;
    }

    std::string user_dir = UserStateDir();
    g_state_dir_private = !user_dir.empty();
    g_state_dir = g_state_dir_private ? user_dir : exe_dir;
}

bool AppConfigEnsureDirectory(void)
{
    ResolveStateDir();

    std::string dir = TrimTrailingSeparators(g_state_dir);
    if (dir.empty())
        return true;

    std::error_code ec;
    if (std::filesystem::is_directory(dir, ec))
        return true;

    std::filesystem::create_directories(dir, ec);
    if (ec)
    {
        LOG_ERROR("Failed to create config directory %s: %s", dir.c_str(), ec.message().c_str());
        return false;
    }

    if (g_state_dir_private)
    {
        std::filesystem::permissions(dir, std::filesystem::perms::owner_all,
                                     std::filesystem::perm_options::replace, ec);
        if (ec)
            LOG_WARN("Failed to set permissions on config directory %s: %s", dir.c_str(), ec.message().c_str());
    }
    return true;
}

// rotating buffer pool so back-to-back calls do not clobber each other
const char *AppConfigPath(const char *name)
{
    static char bufs[4][1024];
    static int idx = 0;
    if (name == NULL)
        return name;

    if (IsAbsolutePath(name))
        return name;

    ResolveStateDir();

    char *out = bufs[idx];
    idx = (idx + 1) % 4;
    int written = snprintf(out, sizeof(bufs[0]), "%s%s", g_state_dir.c_str(), name);
    if (written < 0 || (size_t)written >= sizeof(bufs[0]))
        LOG_ERROR("Config path too long: %s%s", g_state_dir.c_str(), name);
    return out;
}

/* legacy global reference body, captured on load for one-time mission migration */
static int g_legacy_reference_body_default = 0;

int GetLegacyReferenceBodyDefault(void)
{
    return g_legacy_reference_body_default;
}

static bool g_config_was_reset = false;

bool AppConfigWasReset(void)
{
    return g_config_was_reset;
}

/* best-effort backup; never aborts startup */
static bool BackupConfigFile(const char *resolved_path)
{
    if (!resolved_path || !FileExists(resolved_path))
        return false;

    char backup_path[1088];
    snprintf(backup_path, sizeof(backup_path), "%s.bak", resolved_path);

    char *text = LoadFileText(resolved_path);
    if (!text)
    {
        LOG_ERROR("Config backup failed: could not read %s", resolved_path);
        return false;
    }

    bool ok = SaveFileText(backup_path, text);
    UnloadFileText(text);

    if (!ok)
    {
        LOG_ERROR("Config backup failed: could not write %s", backup_path);
        return false;
    }

    LOG_INFO("Config backed up to %s", backup_path);
    return true;
}

// read the json file and grab our settings
void LoadAppConfig(const char *filename, AppConfig *config)
{
    bool layout_migrated = false;

    filename = AppConfigPath(filename);

    // default theme configuration
    strcpy(config->theme, "default");
    config->show_markers = true;      
    config->show_statistics = false;  
    config->show_support_button = true;  
    config->limit_map_zoomout = true;
    config->force_sat_dots = false;
    config->sat_icon_scale = 1.0f;
    config->camera_smoothing_2d = false;
    config->camera_smoothing_3d = true;
    config->highlight_sunlit = false;
    config->show_slant_range = false;
    config->show_scattering = true;
    config->show_skybox = true;       
    config->show_sun = true;          
    config->show_sun_flare = true;    
    config->show_sun_anamorphic = false; // default: opt-in
    config->show_ecliptic_frame = false; 
    config->show_ground_coverage = true; 
    config->show_apsides = true;      
    config->show_earth_texture = true;  
    config->show_latlon_grid = true;    
    config->show_country_borders = true;  
    config->show_coast_lines = true;   
    config->show_tutorial = false;
    config->advanced_mode = false;
    config->hint_vsync = true;
    config->use_local_time = true;
    config->night_mode = false;
    config->discord_rpc_enabled = true;
    config->first_day_of_week = 1;
    config->custom_data_source_count = 0;
    config->retlector_group_count = 0;
    config->retlector_groups_fetched = false;
    config->custom_entry_count = 0;
    config->data_stale_threshold_seconds = STALE_THRESHOLD_DEFAULT;
    config->auto_repull_stale = false;
    config->network_timeout_seconds = 45;
    config->max_satellites = DEFAULT_MAX_SATELLITES;
    config->file_log_level = 2;
    config->log_file_max_kb = 500;
    config->prop_use_short_period = true;
    config->active_sat_count = 0;
    config->has_saved_selection = false;
    config->tool_settings.count = 0;  // tool-owned settings start empty

    // default rotator settings (mirror the static defaults in rotator.cpp)
    {
        RotatorSettings *R = &config->rotator_settings;
        strcpy(R->protocol, "rotctld");
        strcpy(R->host, "127.0.0.1");
        strcpy(R->port, "4533");
        strcpy(R->get_fmt, "p");
        strcpy(R->set_fmt, "P %.1f %.1f");
        R->custom_cmd[0] = '\0';
        strcpy(R->park_az, "180.0");
        strcpy(R->park_el, "0.0");
        strcpy(R->lead_time, "30");
        strcpy(R->los_hold_s, "20");
        R->auto_steer = true;
        R->steer_mode = 0; // ROTATOR_STEER_POLAR
        strcpy(R->min_el_track, "0.0");
        strcpy(R->max_el_track, "89.0");
        strcpy(R->az_min, "0.0");
        strcpy(R->az_max, "360.0");
        strcpy(R->rate_limit_deg_s, "6.0");
        strcpy(R->slew_tol_deg, "1.0");
        strcpy(R->slew_timeout_s, "60.0");
        strcpy(R->comm_timeout_s, "3.0");
        strcpy(R->send_interval_ms, "150");
        R->az_wrap_mode = 0;
        R->park_on_exit = true;
        R->park_between_passes = true;
        R->queue_tracking = false;
    }

    // default UI layout (first-run state)
    {
        UILayoutPersist *L = &config->ui_layout;
        L->left_sidebar_width = 300.0f;
        L->right_sidebar_width = 300.0f;
        L->left_sidebar_visible = true;
        L->right_sidebar_visible = true;
        L->left_sidebar_hidden = false;
        L->right_sidebar_hidden = false;
        L->left_restore_width = 300.0f;
        L->right_restore_width = 300.0f;

        for (int i = 0; i < MAX_PANELS; i++)
        {
            L->left_panel_order[i] = -1;
            L->right_panel_order[i] = -1;
            L->left_panel_open[i] = false;
            L->right_panel_open[i] = false;
            L->panel_enabled[i] = false;
        }

        int li = 0, ri = 0;
        for (int i = 0; i < PANEL_COUNT; i++)
        {
            const PanelDef *def = &g_panel_defs[i];
            if (def->default_side == SIDEBAR_LEFT)
            {
                L->left_panel_order[li] = def->id;
                L->left_panel_open[li] = def->default_open;
                li++;
            }
            else
            {
                L->right_panel_order[ri] = def->id;
                L->right_panel_open[ri] = def->default_open;
                ri++;
            }
            L->panel_enabled[def->id] = def->default_enabled;
        }
    }

    bool need_first_run = false;

    if (FileExists(filename))
    {
        LOG_INFO("Loading config from %s", filename);
        char *text = LoadFileText(filename);
        bool incompatible = false;
        const char *incompat_reason = NULL;
        if (text)
        {
            nlohmann::json root = nlohmann::json::object();
            bool parsed = true;
            try
            {
                root = nlohmann::json::parse(text);
            }
            catch (const std::exception &)
            {
                parsed = false;
            }

            if (!parsed)
            {
                incompatible = true;
                incompat_reason = "JSON parse error";
                UnloadFileText(text);
                text = NULL;
            }
            else if (!root.is_object())
            {
                incompatible = true;
                incompat_reason = "root is not a JSON object";
                UnloadFileText(text);
                text = NULL;
            }
            else if (root.value("config_version", 0) != CONFIG_SCHEMA_VERSION)
            {
                incompatible = true;
                incompat_reason = "config_version mismatch";
                UnloadFileText(text);
                text = NULL;
            }

            if (text)
            {
                if (root.is_object())
                {
                    auto get_bool = [&root](const char *key, bool def) {
                        auto it = root.find(key);
                        if (it != root.end() && it->is_boolean())
                            return it->get<bool>();
                        return def;
                    };
                    auto get_int = [&root](const char *key, int def) {
                        auto it = root.find(key);
                        if (it != root.end() && it->is_number_integer())
                            return it->get<int>();
                        return def;
                    };
                    auto get_float = [&root](const char *key, float def) {
                        auto it = root.find(key);
                        if (it != root.end() && it->is_number())
                            return it->get<float>();
                        return def;
                    };
                    auto get_str = [&root](const char *key, const char *def, char *dst, size_t dst_size) {
                        auto it = root.find(key);
                        if (it != root.end() && it->is_string())
                            copy_str(dst, dst_size, it->get<std::string>());
                        else if (def)
                            copy_str(dst, dst_size, def);
                    };

                    get_str("theme", "default", config->theme, sizeof(config->theme));
                    config->window_width = get_int("window_width", config->window_width);
                    config->window_height = get_int("window_height", config->window_height);
                    config->window_x = get_int("window_x", config->window_x);
                    config->window_y = get_int("window_y", config->window_y);
                    config->window_maximized = get_bool("window_maximized", config->window_maximized);
                    config->has_window_placement = get_bool("has_window_placement", config->has_window_placement);
                    config->fullscreen = get_bool("fullscreen", config->fullscreen);
                    config->target_fps = get_int("target_fps", config->target_fps);
                    config->ui_scale = get_float("ui_scale", config->ui_scale);
                    config->earth_rotation_offset = get_float("earth_rotation_offset", config->earth_rotation_offset);
                    config->orbits_to_draw = get_float("orbits_to_draw", config->orbits_to_draw);
                    config->data_stale_threshold_seconds = get_int("data_stale_threshold_seconds", config->data_stale_threshold_seconds);
                    config->auto_repull_stale = get_bool("auto_repull_stale", config->auto_repull_stale);
                    config->network_timeout_seconds = get_int("network_timeout_seconds", config->network_timeout_seconds);
                    if (config->network_timeout_seconds < 15) config->network_timeout_seconds = 15;
                    if (config->network_timeout_seconds > 300) config->network_timeout_seconds = 300;
                    config->max_satellites = get_int("max_satellites", config->max_satellites);
                    if (config->max_satellites < MIN_MAX_SATELLITES) config->max_satellites = MIN_MAX_SATELLITES;
                    if (config->max_satellites > MAX_MAX_SATELLITES) config->max_satellites = MAX_MAX_SATELLITES;
                    config->file_log_level = get_int("file_log_level", config->file_log_level);
                    if (config->file_log_level < 0) config->file_log_level = 0;
                    if (config->file_log_level > 4) config->file_log_level = 4;
                    config->log_file_max_kb = get_int("log_file_max_kb", config->log_file_max_kb);
                    if (config->log_file_max_kb < 16) config->log_file_max_kb = 16;
                    if (config->log_file_max_kb > 102400) config->log_file_max_kb = 102400;
                    config->first_day_of_week = get_int("first_day_of_week", config->first_day_of_week);
                    config->prop_use_short_period = get_bool("prop_use_short_period", config->prop_use_short_period);

                    config->show_clouds = get_bool("show_clouds", config->show_clouds);
                    config->show_night_lights = get_bool("show_night_lights", config->show_night_lights);
                    config->show_markers = get_bool("show_markers", config->show_markers);
                    config->show_statistics = get_bool("show_statistics", config->show_statistics);
                    config->show_support_button = get_bool("show_support_button", config->show_support_button);
                    config->advanced_mode = get_bool("advanced_mode", config->advanced_mode);
                    config->limit_map_zoomout = get_bool("limit_map_zoomout", config->limit_map_zoomout);
                    config->force_sat_dots = get_bool("force_sat_dots", config->force_sat_dots);
                    config->sat_icon_scale = get_float("sat_icon_scale", config->sat_icon_scale);
                    if (config->sat_icon_scale < 0.25f) config->sat_icon_scale = 0.25f;
                    if (config->sat_icon_scale > 4.0f) config->sat_icon_scale = 4.0f;
                    config->camera_smoothing_2d = get_bool("camera_smoothing_2d", config->camera_smoothing_2d);
                    config->camera_smoothing_3d = get_bool("camera_smoothing_3d", config->camera_smoothing_3d);
                    config->highlight_sunlit = get_bool("highlight_sunlit", config->highlight_sunlit);
                    config->show_slant_range = get_bool("show_slant_range", config->show_slant_range);
                    config->show_skybox = get_bool("show_skybox", config->show_skybox);
                    config->show_sun = get_bool("show_sun", config->show_sun);
                    config->show_sun_flare = get_bool("show_sun_flare", config->show_sun_flare);
                    config->show_sun_anamorphic = get_bool("show_sun_anamorphic", config->show_sun_anamorphic);
                    config->show_ecliptic_frame = get_bool("show_ecliptic_frame", config->show_ecliptic_frame);
                    /* Reference body is per-mission; capture the legacy global value once. */
                    {
                        int legacy_ref = get_int("reference_body", 0);
                        if (get_bool("show_orbital_reference", false))
                            legacy_ref = 2; /* legacy Sun-relative flag */
                        if (legacy_ref < 0 || legacy_ref >= REF_BODY_COUNT)
                            legacy_ref = 0;
                        g_legacy_reference_body_default = legacy_ref;
                    }
                    config->show_ground_coverage = get_bool("show_ground_coverage", config->show_ground_coverage);
                    config->show_apsides = get_bool("show_apsides", config->show_apsides);
                    config->show_earth_texture = get_bool("show_earth_texture", config->show_earth_texture);
                    config->show_latlon_grid = get_bool("show_latlon_grid", config->show_latlon_grid);
                    config->show_country_borders = get_bool("show_country_borders", config->show_country_borders);
                    config->show_coast_lines = get_bool("show_coast_lines", config->show_coast_lines);
                    config->show_scattering = get_bool("show_scattering", config->show_scattering);
                    config->hint_vsync = get_bool("hint_vsync", config->hint_vsync);
                    config->show_tutorial = get_bool("show_tutorial", config->show_tutorial);
                    config->use_local_time = get_bool("use_local_time", config->use_local_time);
                    config->night_mode = get_bool("night_mode", config->night_mode);
                    config->discord_rpc_enabled = get_bool("discord_rpc_enabled", config->discord_rpc_enabled);

                    // load manual orbital data entries
                    auto me = root.find("manual_entries");
                    if (me != root.end() && me->is_array())
                    {
                        for (size_t i = 0; i < me->size() && config->manual_entry_count < MAX_MANUAL_ENTRIES; i++)
                        {
                            if (me->at(i).is_string())
                            {
                                std::string v = me->at(i).get<std::string>();
                                int len = (int)v.size();
                                if (len >= 512) len = 511;
                                memcpy(config->manual_entries[config->manual_entry_count], v.c_str(), (size_t)len);
                                config->manual_entries[config->manual_entry_count][len] = '\0';
                                config->manual_entry_count++;
                            }
                        }
                    }

                    // load custom data sources
                    auto cds = root.find("custom_data_sources");
                    if (cds != root.end() && cds->is_array())
                    {
                        for (size_t i = 0; i < cds->size() && config->custom_data_source_count < MAX_CUSTOM_DATA_SOURCES; i++)
                        {
                            if (!cds->at(i).is_object())
                                continue;
                            const nlohmann::json &o = cds->at(i);
                            auto nm = o.find("name");
                            auto ur = o.find("url");
                            if (nm == o.end() || ur == o.end())
                                continue;
                            CustomDataSource *s = &config->custom_data_sources[config->custom_data_source_count];
                            if (nm->is_string())
                                copy_str(s->name, sizeof(s->name), nm->get<std::string>());
                            if (ur->is_string())
                                copy_str(s->url, sizeof(s->url), ur->get<std::string>());

                            // parse preferred format
                            s->preferred_format = FORMAT_TLE;
                            auto fmt = o.find("preferred_format");
                            if (fmt != o.end() && fmt->is_string())
                            {
                                std::string fmt_buf = fmt->get<std::string>();
                                if (fmt_buf == "OMM_JSON")
                                    s->preferred_format = FORMAT_OMM_JSON;
                                else if (fmt_buf == "OMM_CSV")
                                    s->preferred_format = FORMAT_OMM_CSV;
                            }
                            s->selected = false;
                            config->custom_data_source_count++;
                        }
                    }

                    // load retlector groups (cached from API)
                    auto rg = root.find("retlector_groups");
                    if (rg != root.end() && rg->is_array())
                    {
                        for (size_t i = 0; i < rg->size() && config->retlector_group_count < MAX_RETLECTOR_GROUPS; i++)
                        {
                            if (!rg->at(i).is_object())
                                continue;
                            const nlohmann::json &o = rg->at(i);
                            RetlectorGroup *g = &config->retlector_groups[config->retlector_group_count];
                            memset(g, 0, sizeof(RetlectorGroup));
                            auto nm = o.find("name");
                            if (nm != o.end() && nm->is_string())
                                copy_str(g->name, sizeof(g->name), nm->get<std::string>());
                            auto csv = o.find("csv_endpoint");
                            if (csv != o.end() && csv->is_string())
                                copy_str(g->csv_endpoint, sizeof(g->csv_endpoint), csv->get<std::string>());
                            auto sel = o.find("selected");
                            if (sel != o.end() && sel->is_boolean())
                                g->selected = sel->get<bool>();
                            config->retlector_group_count++;
                        }
                        config->retlector_groups_fetched = (config->retlector_group_count > 0);
                    }

                    // load custom entries (pasted orbital data)
                    auto ce = root.find("custom_entries");
                    if (ce != root.end() && ce->is_array())
                    {
                        for (size_t i = 0; i < ce->size() && config->custom_entry_count < MAX_CUSTOM_ENTRIES; i++)
                        {
                            if (!ce->at(i).is_object())
                                continue;
                            const nlohmann::json &o = ce->at(i);
                            auto data = o.find("data");
                            if (data == o.end())
                                continue;
                            CustomEntry *e = &config->custom_entries[config->custom_entry_count];
                            memset(e, 0, sizeof(CustomEntry));
                            if (data->is_string())
                                copy_str(e->data, sizeof(e->data), data->get<std::string>());
                            auto fmt = o.find("detected_format");
                            if (fmt != o.end() && fmt->is_number_integer())
                                e->detected_format = (OrbitalDataFormat)fmt->get<int>();
                            auto sel = o.find("selected");
                            if (sel != o.end() && sel->is_boolean())
                                e->selected = sel->get<bool>();
                            config->custom_entry_count++;
                        }
                    }

                    // load unified locations (markers + home merged into one list)
                    location_count = 0;
                    auto locs = root.find("locations");
                    if (locs != root.end() && locs->is_array())
                    {
                        for (size_t i = 0; i < locs->size() && location_count < MAX_LOCATIONS; i++)
                        {
                            if (!locs->at(i).is_object())
                                continue;
                            const nlohmann::json &o = locs->at(i);
                            auto nm = o.find("name");
                            auto la = o.find("lat");
                            auto lo = o.find("lon");
                            if (nm == o.end() || la == o.end() || lo == o.end())
                                continue;
                            Location *loc = &locations[location_count];
                            memset(loc, 0, sizeof(Location));
                            if (nm->is_string())
                                copy_str(loc->name, sizeof(loc->name), nm->get<std::string>());
                            if (la->is_number())
                                loc->lat = la->get<float>();
                            if (lo->is_number())
                                loc->lon = lo->get<float>();
                            loc->alt = 0.0f;
                            auto alt = o.find("alt");
                            if (alt != o.end() && alt->is_number())
                                loc->alt = alt->get<float>();
                            loc->is_home = false;
                            auto home = o.find("is_home");
                            if (home != o.end() && home->is_boolean())
                                loc->is_home = home->get<bool>();
                            location_count++;
                        }
                    }

                    // migrate legacy home_location + markers into the unified list
                    if (location_count == 0)
                    {
                        auto hl = root.find("home_location");
                        if (hl != root.end() && hl->is_object())
                        {
                            const nlohmann::json &o = *hl;
                            char name[64] = "Home";
                            float lat = 0.0f, lon = 0.0f, alt = 0.0f;
                            auto nm = o.find("name");
                            if (nm != o.end() && nm->is_string())
                                copy_str(name, sizeof(name), nm->get<std::string>());
                            auto la = o.find("lat");
                            if (la != o.end() && la->is_number())
                                lat = la->get<float>();
                            auto lo = o.find("lon");
                            if (lo != o.end() && lo->is_number())
                                lon = lo->get<float>();
                            auto at = o.find("alt");
                            if (at != o.end() && at->is_number())
                                alt = at->get<float>();

                            int idx = AddLocation(name, lat, lon, alt);
                            if (idx >= 0)
                                SetHomeLocation(idx);
                        }

                        // migrate legacy markers (non-home) into the list
                        auto ms = root.find("markers");
                        if (ms != root.end() && ms->is_array())
                        {
                            for (size_t i = 0; i < ms->size(); i++)
                            {
                                if (!ms->at(i).is_object())
                                    continue;
                                const nlohmann::json &o = ms->at(i);
                                auto nm = o.find("name");
                                auto la = o.find("lat");
                                auto lo = o.find("lon");
                                if (nm == o.end() || la == o.end() || lo == o.end())
                                    continue;
                                char name[64] = "";
                                float lat = 0.0f, lon = 0.0f, alt = 0.0f;
                                if (nm->is_string())
                                    copy_str(name, sizeof(name), nm->get<std::string>());
                                if (la->is_number())
                                    lat = la->get<float>();
                                if (lo->is_number())
                                    lon = lo->get<float>();
                                auto at = o.find("alt");
                                if (at != o.end() && at->is_number())
                                    alt = at->get<float>();
                                AddLocation(name, lat, lon, alt);
                            }
                        }
                    }

                    /* exactly one location must be flagged home */
                    if (location_count == 0)
                    {
                        int idx = AddLocation("Home", 0.0f, 0.0f, 0.0f);
                        if (idx >= 0)
                            SetHomeLocation(idx);
                        LOG_WARN("No saved locations found; created default Home location");
                    }
                    else
                    {
                        int home_idx = GetHomeLocationIndex();
                        if (home_idx < 0)
                        {
                            SetHomeLocation(0);
                            LOG_WARN("No saved home location found; promoted '%s'",
                                     locations[0].name);
                        }
                        else
                        {
                            /* SetHomeLocation also clears duplicate home flags. */
                            SetHomeLocation(home_idx);
                        }
                    }

                    // load UI layout (sidebar geometry + panel arrangement)
                    {
                        UILayoutPersist *L = &config->ui_layout;
                        auto ul = root.find("ui_layout");
                        if (ul != root.end() && ul->is_object())
                        {
                            auto get_val = [&ul](const char *key, float def) -> float {
                                auto it = ul->find(key);
                                if (it != ul->end() && it->is_number())
                                    return it->get<float>();
                                return def;
                            };
                            auto get_b = [&ul](const char *key, bool def) -> bool {
                                auto it = ul->find(key);
                                if (it != ul->end() && it->is_boolean())
                                    return it->get<bool>();
                                return def;
                            };

                            L->left_sidebar_width = get_val("left_sidebar_width", L->left_sidebar_width);
                            L->right_sidebar_width = get_val("right_sidebar_width", L->right_sidebar_width);
                            L->left_sidebar_visible = get_b("left_sidebar_visible", L->left_sidebar_visible);
                            L->right_sidebar_visible = get_b("right_sidebar_visible", L->right_sidebar_visible);
                            L->left_sidebar_hidden = get_b("left_sidebar_hidden", L->left_sidebar_hidden);
                            L->right_sidebar_hidden = get_b("right_sidebar_hidden", L->right_sidebar_hidden);
                            L->left_restore_width = get_val("left_restore_width", L->left_restore_width);
                            L->right_restore_width = get_val("right_restore_width", L->right_restore_width);

                            // one-time migration: older settings stored absolute (ui_scale-scaled) widths; divide by ui_scale
                            bool widths_logical = false;
                            auto wl = ul->find("widths_logical");
                            if (wl != ul->end() && wl->is_boolean())
                                widths_logical = wl->get<bool>();
                            if (!widths_logical)
                            {
                                float s = config->ui_scale;
                                if (s < 0.5f) s = 0.5f;
                                L->left_sidebar_width  /= s;
                                L->right_sidebar_width /= s;
                                L->left_restore_width  /= s;
                                L->right_restore_width /= s;
                                layout_migrated = true;
                            }

                            auto read_int_array = [&ul](const char *key, int *dst) {
                                auto it = ul->find(key);
                                if (it == ul->end() || !it->is_array())
                                    return;
                                int n = (int)it->size();
                                if (n > MAX_PANELS) n = MAX_PANELS;
                                for (int i = 0; i < n; i++)
                                    if (it->at(i).is_number_integer())
                                        dst[i] = it->at(i).get<int>();
                            };
                            auto read_bool_array = [&ul](const char *key, bool *dst) {
                                auto it = ul->find(key);
                                if (it == ul->end() || !it->is_array())
                                    return;
                                int n = (int)it->size();
                                if (n > MAX_PANELS) n = MAX_PANELS;
                                for (int i = 0; i < n; i++)
                                    if (it->at(i).is_boolean())
                                        dst[i] = it->at(i).get<bool>();
                            };

                            read_int_array("left_panel_order", L->left_panel_order);
                            read_int_array("right_panel_order", L->right_panel_order);
                            read_bool_array("left_panel_open", L->left_panel_open);
                            read_bool_array("right_panel_open", L->right_panel_open);
                            read_bool_array("panel_enabled", L->panel_enabled);
                        }
                    }

                    // load tool-owned settings (generic key-value store)
                    {
                        auto ts = root.find("tool_settings");
                        if (ts != root.end() && ts->is_array())
                        {
                            config->tool_settings.count = 0;
                            for (size_t i = 0; i < ts->size() && config->tool_settings.count < MAX_TOOL_SETTINGS; i++)
                            {
                                if (!ts->at(i).is_object())
                                    continue;
                                const nlohmann::json &o = ts->at(i);
                                ToolSetting *s = &config->tool_settings.entries[config->tool_settings.count];
                                auto k = o.find("key");
                                auto v = o.find("value");
                                if (k == o.end() || v == o.end())
                                    continue;
                                // drop settings owned by the removed Scope/Doppler panels
                                if (k->is_string())
                                {
                                    const std::string &key = k->get<std::string>();
                                    if (key.rfind("scope.", 0) == 0 ||
                                        key.rfind("doppler.", 0) == 0)
                                        continue;
                                }
                                if (k->is_string())
                                    copy_str(s->key, sizeof(s->key), k->get<std::string>());
                                if (v->is_string())
                                    copy_str(s->value, sizeof(s->value), v->get<std::string>());
                                config->tool_settings.count++;
                            }
                        }
                    }

                    // load rotator settings
                    {
                        RotatorSettings *R = &config->rotator_settings;
                        auto rot = root.find("rotator_settings");
                        if (rot != root.end() && rot->is_object())
                        {
                            auto get_s = [rot](const char *key, char *dst, size_t size) {
                                auto it = rot->find(key);
                                if (it != rot->end() && it->is_string())
                                    copy_str(dst, size, it->get<std::string>());
                            };
                            get_s("protocol", R->protocol, sizeof(R->protocol));
                            get_s("host", R->host, sizeof(R->host));
                            get_s("port", R->port, sizeof(R->port));
                            get_s("get_fmt", R->get_fmt, sizeof(R->get_fmt));
                            get_s("set_fmt", R->set_fmt, sizeof(R->set_fmt));
                            get_s("custom_cmd", R->custom_cmd, sizeof(R->custom_cmd));
                            get_s("park_az", R->park_az, sizeof(R->park_az));
                            get_s("park_el", R->park_el, sizeof(R->park_el));
                            get_s("lead_time", R->lead_time, sizeof(R->lead_time));
                            get_s("los_hold_s", R->los_hold_s, sizeof(R->los_hold_s));
                            // additive, missing fields keep defaults
                            get_s("min_el_track", R->min_el_track, sizeof(R->min_el_track));
                            get_s("max_el_track", R->max_el_track, sizeof(R->max_el_track));
                            get_s("az_min", R->az_min, sizeof(R->az_min));
                            get_s("az_max", R->az_max, sizeof(R->az_max));
                            get_s("rate_limit_deg_s", R->rate_limit_deg_s, sizeof(R->rate_limit_deg_s));
                            get_s("slew_tol_deg", R->slew_tol_deg, sizeof(R->slew_tol_deg));
                            get_s("slew_timeout_s", R->slew_timeout_s, sizeof(R->slew_timeout_s));
                            get_s("comm_timeout_s", R->comm_timeout_s, sizeof(R->comm_timeout_s));
                            get_s("send_interval_ms", R->send_interval_ms, sizeof(R->send_interval_ms));
                            auto a = rot->find("auto_steer");
                            if (a != rot->end() && a->is_boolean())
                                R->auto_steer = a->get<bool>();
                            auto sm = rot->find("steer_mode");
                            if (sm != rot->end() && sm->is_number_integer())
                                R->steer_mode = sm->get<int>();
                            auto aw = rot->find("az_wrap_mode");
                            if (aw != rot->end() && aw->is_number_integer())
                                R->az_wrap_mode = aw->get<int>();
                            auto pe = rot->find("park_on_exit");
                            if (pe != rot->end() && pe->is_boolean())
                                R->park_on_exit = pe->get<bool>();
                            auto pbp = rot->find("park_between_passes");
                            if (pbp != rot->end() && pbp->is_boolean())
                                R->park_between_passes = pbp->get<bool>();
                            auto qt = rot->find("queue_tracking");
                            if (qt != rot->end() && qt->is_boolean())
                                R->queue_tracking = qt->get<bool>();
                        }
                    }

                    {
                        auto rq = root.find("rotator_queue");
                        RotatorDecodeQueue(rq != root.end() ? *rq : nlohmann::json::array());
                    }

                    // load active satellite selection (NORAD ids)
                    config->active_sat_count = 0;
                    {
                        auto as = root.find("active_sat_ids");
                        if (as != root.end() && as->is_array())
                        {
                            config->has_saved_selection = true;
                            for (size_t i = 0; i < as->size() && config->active_sat_count < config->max_satellites; i++)
                            {
                                if (as->at(i).is_number_unsigned())
                                    config->active_sat_ids[config->active_sat_count++] = (uint32_t)as->at(i).get<uint64_t>();
                                else if (as->at(i).is_number_integer())
                                    config->active_sat_ids[config->active_sat_count++] = (uint32_t)as->at(i).get<int64_t>();
                            }
                        }
                    }
                }

                UnloadFileText(text);
                LOG_INFO("Config loaded: theme=%s, %dx%d, %d locations, %d custom sources, %d retlector groups, %d custom entries, stale_threshold=%d",
                         config->theme, config->window_width, config->window_height,
                         location_count, config->custom_data_source_count,
                         config->retlector_group_count, config->custom_entry_count,
                         config->data_stale_threshold_seconds);
            }
        }
        else
        {
            incompatible = true;
            incompat_reason = "file could not be read";
        }

        if (incompatible)
        {
            char backup_src[1024];
            snprintf(backup_src, sizeof(backup_src), "%s", filename);
            BackupConfigFile(backup_src);
            LOG_WARN("Config at %s is incompatible (%s); backed up to %s.bak and resetting to defaults",
                     filename, incompat_reason ? incompat_reason : "unknown", filename);
            g_config_was_reset = true;
            need_first_run = true;
        }
    }
    else {
        need_first_run = true;
    }

    if (need_first_run)
    {
        LOG_INFO("No usable config file at %s -- showing first-run dialog", filename);
        strcpy(config->theme, "default");
        config->window_width = 1920;
        config->window_height = 1080;
        config->fullscreen = false;
        config->target_fps = 120;
        config->ui_scale = 1.15;
        config->earth_rotation_offset = 0.00;
        config->orbits_to_draw = 3.00;
        config->show_statistics = false;
        config->show_support_button = true;
        config->advanced_mode = false;
        config->limit_map_zoomout = true;
        config->force_sat_dots = false;
        config->sat_icon_scale = 1.0f;
        config->hint_vsync = true;
        config->night_mode = false;
        config->discord_rpc_enabled = true;
        config->max_satellites = DEFAULT_MAX_SATELLITES;
        config->prop_use_short_period = true;
        // first run: a single default home location, no forced example marker
        location_count = 0;
        int home_idx = AddLocation("Home", 0.0f, 0.0f, 0.0f);
        if (home_idx >= 0)
            SetHomeLocation(home_idx);

        /* first boot only: default layer state = the Visual preset */
        ApplyLayerPreset(config, LAYER_PRESET_VISUAL);

        config->show_tutorial = true;

        SaveAppConfig(filename, config);
    }

    /* persist the one-time width-unit migration so it never runs twice */
    if (layout_migrated)
        SaveAppConfig(filename, config);

    /* apply the persisted runtime satellite limit before any data loading */
    SetMaxSatellites(config->max_satellites);

    TLEscopeSetCurlTimeoutSeconds(config->network_timeout_seconds);

    // load theme from the selected theme directory
    ThemeInitDefaults(&g_theme);
    if (!ThemeLoad(config->theme, &g_theme))
    {
        LOG_WARN("Failed to load theme '%s', using defaults", config->theme);
    }
}

void SaveAppConfig(const char *filename, AppConfig *config)
{
    filename = AppConfigPath(filename);

    nlohmann::json root = nlohmann::json::object();

    root["config_version"] = CONFIG_SCHEMA_VERSION;
    root["theme"] = config->theme;
    root["window_width"] = config->window_width;
    root["window_height"] = config->window_height;
    root["window_x"] = config->window_x;
    root["window_y"] = config->window_y;
    root["window_maximized"] = config->window_maximized;
    root["has_window_placement"] = config->has_window_placement;
    root["fullscreen"] = config->fullscreen;
    root["target_fps"] = config->target_fps;
    root["ui_scale"] = config->ui_scale;
    root["earth_rotation_offset"] = config->earth_rotation_offset;
    root["orbits_to_draw"] = config->orbits_to_draw;
    root["show_clouds"] = config->show_clouds;
    root["show_night_lights"] = config->show_night_lights;
    root["show_markers"] = config->show_markers;
    root["show_statistics"] = config->show_statistics;
    root["show_support_button"] = config->show_support_button;
    root["advanced_mode"] = config->advanced_mode;
    root["limit_map_zoomout"] = config->limit_map_zoomout;
    root["force_sat_dots"] = config->force_sat_dots;
    root["sat_icon_scale"] = config->sat_icon_scale;
    root["camera_smoothing_2d"] = config->camera_smoothing_2d;
    root["camera_smoothing_3d"] = config->camera_smoothing_3d;
    root["highlight_sunlit"] = config->highlight_sunlit;
    root["show_slant_range"] = config->show_slant_range;
    root["show_scattering"] = config->show_scattering;
    root["show_skybox"] = config->show_skybox;
    root["show_sun"] = config->show_sun;
    root["show_sun_flare"] = config->show_sun_flare;
    root["show_sun_anamorphic"] = config->show_sun_anamorphic;
    root["show_ecliptic_frame"] = config->show_ecliptic_frame;
    root["show_ground_coverage"] = config->show_ground_coverage;
    root["show_apsides"] = config->show_apsides;
    root["show_earth_texture"] = config->show_earth_texture;
    root["show_latlon_grid"] = config->show_latlon_grid;
    root["show_country_borders"] = config->show_country_borders;
    root["show_coast_lines"] = config->show_coast_lines;
    root["hint_vsync"] = config->hint_vsync;
    root["show_tutorial"] = config->show_tutorial;
    root["use_local_time"] = config->use_local_time;
    root["night_mode"] = config->night_mode;
    root["discord_rpc_enabled"] = config->discord_rpc_enabled;
    root["first_day_of_week"] = config->first_day_of_week;
    root["data_stale_threshold_seconds"] = config->data_stale_threshold_seconds;
    root["auto_repull_stale"] = config->auto_repull_stale;
    root["network_timeout_seconds"] = config->network_timeout_seconds;
    root["max_satellites"] = config->max_satellites;
    root["file_log_level"] = config->file_log_level;
    root["log_file_max_kb"] = config->log_file_max_kb;
    root["prop_use_short_period"] = config->prop_use_short_period;

    if (config->custom_data_source_count > 0)
    {
        nlohmann::json arr = nlohmann::json::array();
        for (int i = 0; i < config->custom_data_source_count; i++)
        {
            const CustomDataSource &s = config->custom_data_sources[i];
            const char *fmt = "TLE";
            if (s.preferred_format == FORMAT_OMM_JSON) fmt = "OMM_JSON";
            else if (s.preferred_format == FORMAT_OMM_CSV) fmt = "OMM_CSV";
            arr.push_back(nlohmann::json{
                {"name", s.name},
                {"url", s.url},
                {"preferred_format", fmt}});
        }
        root["custom_data_sources"] = arr;
    }

    if (config->manual_entry_count > 0)
    {
        nlohmann::json arr = nlohmann::json::array();
        for (int i = 0; i < config->manual_entry_count; i++)
            arr.push_back(config->manual_entries[i]);
        root["manual_entries"] = arr;
    }

    // save retlector groups (cached from API)
    if (config->retlector_group_count > 0)
    {
        nlohmann::json arr = nlohmann::json::array();
        for (int i = 0; i < config->retlector_group_count; i++)
        {
            const RetlectorGroup &g = config->retlector_groups[i];
            arr.push_back(nlohmann::json{
                {"name", g.name},
                {"csv_endpoint", g.csv_endpoint},
                {"selected", g.selected}});
        }
        root["retlector_groups"] = arr;
    }

    // save custom entries (pasted orbital data)
    if (config->custom_entry_count > 0)
    {
        nlohmann::json arr = nlohmann::json::array();
        for (int i = 0; i < config->custom_entry_count; i++)
        {
            const CustomEntry &e = config->custom_entries[i];
            arr.push_back(nlohmann::json{
                {"data", e.data},
                {"detected_format", (int)e.detected_format},
                {"selected", e.selected}});
        }
        root["custom_entries"] = arr;
    }

    {
        nlohmann::json arr = nlohmann::json::array();
        for (int i = 0; i < location_count; i++)
        {
            arr.push_back(nlohmann::json{
                {"name", locations[i].name},
                {"lat", locations[i].lat},
                {"lon", locations[i].lon},
                {"alt", locations[i].alt},
                {"is_home", locations[i].is_home}});
        }
        root["locations"] = arr;
    }

    // -- UI layout (sidebar geometry + panel arrangement) -----------------
    {
        const UILayoutPersist *L = &config->ui_layout;
        nlohmann::json ul = nlohmann::json::object();
        ul["left_sidebar_width"] = L->left_sidebar_width;
        ul["right_sidebar_width"] = L->right_sidebar_width;
        ul["left_sidebar_visible"] = L->left_sidebar_visible;
        ul["right_sidebar_visible"] = L->right_sidebar_visible;
        ul["left_sidebar_hidden"] = L->left_sidebar_hidden;
        ul["right_sidebar_hidden"] = L->right_sidebar_hidden;
        ul["left_restore_width"] = L->left_restore_width;
        ul["right_restore_width"] = L->right_restore_width;
        /* marker: sidebar widths are stored in base (ui_scale == 1) units */
        ul["widths_logical"] = true;

        nlohmann::json left_order = nlohmann::json::array();
        nlohmann::json right_order = nlohmann::json::array();
        nlohmann::json left_open = nlohmann::json::array();
        nlohmann::json right_open = nlohmann::json::array();
        nlohmann::json panel_enabled = nlohmann::json::array();
        for (int i = 0; i < MAX_PANELS; i++)
        {
            left_order.push_back(L->left_panel_order[i]);
            right_order.push_back(L->right_panel_order[i]);
            left_open.push_back(L->left_panel_open[i]);
            right_open.push_back(L->right_panel_open[i]);
            panel_enabled.push_back(L->panel_enabled[i]);
        }
        ul["left_panel_order"] = left_order;
        ul["right_panel_order"] = right_order;
        ul["left_panel_open"] = left_open;
        ul["right_panel_open"] = right_open;
        ul["panel_enabled"] = panel_enabled;

        root["ui_layout"] = ul;
    }

    // -- rotator settings ------------------------------------------------
    {
        const RotatorSettings *R = &config->rotator_settings;
        root["rotator_settings"] = nlohmann::json{
            {"protocol", R->protocol},
            {"host", R->host},
            {"port", R->port},
            {"get_fmt", R->get_fmt},
            {"set_fmt", R->set_fmt},
            {"custom_cmd", R->custom_cmd},
            {"park_az", R->park_az},
            {"park_el", R->park_el},
            {"lead_time", R->lead_time},
            {"los_hold_s", R->los_hold_s},
            {"auto_steer", R->auto_steer},
            {"steer_mode", R->steer_mode},
            {"min_el_track", R->min_el_track},
            {"max_el_track", R->max_el_track},
            {"az_min", R->az_min},
            {"az_max", R->az_max},
            {"rate_limit_deg_s", R->rate_limit_deg_s},
            {"slew_tol_deg", R->slew_tol_deg},
            {"slew_timeout_s", R->slew_timeout_s},
            {"comm_timeout_s", R->comm_timeout_s},
            {"send_interval_ms", R->send_interval_ms},
            {"az_wrap_mode", R->az_wrap_mode},
            {"park_on_exit", R->park_on_exit},
            {"park_between_passes", R->park_between_passes},
            {"queue_tracking", R->queue_tracking}};
    }

    {
        nlohmann::json rq;
        RotatorSerializeQueue(rq);
        root["rotator_queue"] = rq;
    }

    // -- tool-owned settings (generic key-value store) --------------------
    if (config->tool_settings.count > 0)
    {
        nlohmann::json arr = nlohmann::json::array();
        for (int i = 0; i < config->tool_settings.count; i++)
        {
            const ToolSetting &s = config->tool_settings.entries[i];
            arr.push_back(nlohmann::json{{"key", s.key}, {"value", s.value}});
        }
        root["tool_settings"] = arr;
    }

    // -- active satellite selection (NORAD ids) ---------------------------
    {
        nlohmann::json arr = nlohmann::json::array();
        for (int i = 0; i < config->active_sat_count; i++)
            arr.push_back(config->active_sat_ids[i]);
        root["active_sat_ids"] = arr;
    }

    FILE *file = fopen(filename, "w");
    if (!file)
    {
        LOG_ERROR("Failed to save config to %s", filename);
        return;
    }
    LOG_INFO("Saving config to %s", filename);
    std::string out = root.dump(4);
    fwrite(out.c_str(), 1, out.size(), file);
    fwrite("\n", 1, 1, file);
    fclose(file);
}
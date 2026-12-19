static void debug_save_options(void) {
    fe3h_debug_configure();
    settings_save();
}


static const DebugSummary &debug_view(void) {
    static DebugSummary summary;
    static unsigned epoch;
    static uint64_t refreshed;
    const uint64_t now = SDL_GetTicksNS();
    const unsigned current = fe3h_debug_epoch();
    if (current != epoch || now - refreshed >= UINT64_C(500000000)) {
        fe3h_debug_summary(&summary);
        epoch = current;
        refreshed = now;
    }
    return summary;
}

static void debug_fresh_graph(const DebugSummary &s, float width, float height) {
    if (!s.fresh_intervals) {
        ImGui::TextDisabled("Waiting for fresh guest output");
        return;
    }
    ImGui::Text("Fresh %.1f FPS   |   %.2f ms avg", s.fresh_hz, s.fresh_mean);
    if (s.fresh_intervals >= 100) ImGui::Text("1%% low %.1f FPS", s.fresh_one_percent_low);
    else ImGui::TextDisabled("1%% low collecting %u/100", s.fresh_intervals);
    ImGui::SameLine();
    ImGui::Text("  |  Worst %.2f ms", s.fresh_worst);
    ImGui::PlotLines("##fresh-gaps", s.fresh_ms, (int)s.fresh_intervals, 0, nullptr, 0,
                     (float)fmax(16.67, s.fresh_worst), ImVec2(width, height));
}

static void debug_details(const DebugSummary &s, bool full) {
    if (s.update_hz > 0) ImGui::Text("Game updates %.1f/s  |  App Presents %.1f/s", s.update_hz, s.present_hz);
    else ImGui::Text("Game update timing unavailable  |  App Presents %.1f/s", s.present_hz);
    if (s.latest_producer_ns) ImGui::Text("Game update interval %.2f ms", s.latest_producer_ns / 1e6);
    if (s.latest_renderer_ns) ImGui::Text("Render/Present wall %.2f ms", s.latest_renderer_ns / 1e6);
    if (s.gpu_state == DEBUG_GPU_RESOLVED) ImGui::Text("GPU submission envelope %.2f ms", s.latest_gpu_ns / 1e6);
    else ImGui::TextDisabled("GPU timing %s", s.gpu_state == DEBUG_GPU_PENDING ? "pending" : "unavailable");
    uint64_t largest = 0;
    unsigned largest_kind = 0;
    for (unsigned i = 0; i < DEBUG_WAITS; ++i) {
        if (full && s.latest_wait_counts[i]) ImGui::Text("%s  %.2f ms (%u)", debug_wait_names[i], s.latest_waits[i] / 1e6,
                                                        s.latest_wait_counts[i]);
        if (s.latest_waits[i] > largest) largest = s.latest_waits[i], largest_kind = i;
    }
    if (!full && largest) ImGui::Text("%s %.2f ms", debug_wait_names[largest_kind], largest / 1e6);
}

static void tab_debug(void) {
    const float footer_height = ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().ItemSpacing.y;
    opt_begin("##debug", ImGui::GetFontSize() / 34, footer_height);
    opt_section("Collection");
    if (opt_toggle("Collect frame diagnostics", &g_debug_enabled, false,
                   "Records recent frames and waits. Applies immediately.")) {
        if (!g_debug_enabled) {
            g_debug_fresh_overlay = false;
        }
        fe3h_debug_reset_overlay_override();
        debug_save_options();
    }
    bool overlay = fe3h_debug_overlay_visible();
    if (opt_toggle("Gameplay overlay", &overlay, false,
                   "Shows recent fresh frames during play. Shift+F8 toggles it while collecting.")) {
        g_debug_fresh_overlay = overlay;
        if (g_debug_fresh_overlay) g_debug_enabled = true;
        fe3h_debug_reset_overlay_override();
        debug_save_options();
    }
    static const char *const modes[] = {"Simple", "Detailed"};
    int mode = g_debug_overlay_detailed ? 1 : 0;
    if (opt_choice("Overlay detail", &mode, modes, 2, 0, "Detailed includes engine and system timing.")) {
        g_debug_overlay_detailed = mode != 0;
        debug_save_options();
    }
    static const char *const corners[] = {"Top left", "Top right", "Bottom left", "Bottom right"};
    if (opt_choice("Overlay corner", &g_debug_overlay_corner, corners, 4, 2, "Moves the overlay during play.")) settings_save();
    opt_section("Hitch capture");
    if (opt_toggle("Hitch event timeline", &g_debug_event_timeline, false,
                   "Keeps shader, pipeline, upload and wait intervals for F8. Adds tracing overhead while collecting."))
        debug_save_options();
    if (opt_toggle("Automatic hitch capture", &g_debug_auto_hitch, false,
                   "Saves a bounded event timeline when a fresh-frame gap exceeds the threshold. Applies immediately."))
        debug_save_options();
    float threshold = (float)g_debug_hitch_threshold;
    if (opt_slider("Hitch threshold", &threshold, DEBUG_HITCH_MIN_MS, DEBUG_HITCH_MAX_MS, 1,
                   DEBUG_HITCH_DEFAULT_MS, "%.0f ms", "Automatic capture uses the interval between fresh game frames.")) {
        g_debug_hitch_threshold = (int)threshold;
        debug_save_options();
    }
    static const int keys[] = {6, 7, 8, 10, 12};
    static const char *const labels[] = {"F6", "F7", "F8", "F10", "F12"};
    int choice = 2;
    for (int i = 0; i < 5; ++i) if (keys[i] == g_debug_hitch_key) choice = i;
    if (opt_choice("Mark hitch key", &choice, labels, 5, 2, "Saves four seconds before and one second after a mark.")) {
        g_debug_hitch_key = keys[choice];
        debug_save_options();
    }
    opt_end();
    ImGui::BeginDisabled(!fe3h_debug_epoch());
    if (ImGui::Button("Mark hitch")) fe3h_debug_mark();
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::TextWrapped("%s", fe3h_debug_mark_status());
    if (!fe3h_debug_epoch()) return;
    const auto &s = debug_view();
    ImGui::SeparatorText("Recent gameplay frame intervals");
    debug_fresh_graph(s, ImGui::GetContentRegionAvail().x, ImGui::GetFontSize() * 3);
    debug_details(s, true);
}

static void debug_overlay(const ImGuiIO &io, float scale) {
    const auto &s = debug_view();
    const int corner = g_debug_overlay_corner;
    const bool right = corner & 1, bottom = corner & 2;
    const float margin = 16 * scale;
    ImGui::SetNextWindowPos(ImVec2(right ? io.DisplaySize.x - margin : margin,
                                  bottom ? io.DisplaySize.y - margin : margin),
                            ImGuiCond_Always, ImVec2(right ? 1 : 0, bottom ? 1 : 0));
    ImGui::SetNextWindowBgAlpha(0.72f);
    ImGui::Begin("##fresh-frames", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
        ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing |
        ImGuiWindowFlags_NoSavedSettings);
    debug_fresh_graph(s, 290 * scale, 42 * scale);
    if (g_debug_overlay_detailed) {
        debug_details(s, false);
    }
    ImGui::End();
}

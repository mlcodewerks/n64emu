#include "log_window.h"
#include "core.h"
#include "ui_window_layout.h"

ImU32 log_message_color(const LogEntry &entry) {
    if (entry.source == LogSource::Frontend)
        return IM_COL32(96, 192, 255, 255);
    // Match winweg's ExampleAppLog palette exactly.
    switch (entry.level) {
    case RETRO_LOG_WARN:
        return IM_COL32(255, 255, 0, 255);
    case RETRO_LOG_ERROR:
        return IM_COL32(255, 0, 0, 255);
    default:
        return IM_COL32(0, 255, 0, 255);
    }
}
static void draw_frame_times(Core &core, float peak_frontend_frame_ms) {
    if (!ImGui::CollapsingHeader("Frame timing", ImGuiTreeNodeFlags_DefaultOpen))
        return;

    const float frontend_fps = ImGui::GetIO().Framerate;
    if (frontend_fps > 0) {
        ImGui::TextWrapped("Frontend average %.3f ms (%.1f FPS)   Peak average %.3f ms",
                           1000.f / frontend_fps, frontend_fps, peak_frontend_frame_ms);
    }
    auto &times = core.frame_times;
    int window = times.window();
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8);
    if (ImGui::Combo("Core averaging window", &window, "200 frames\0" "600 frames\0" "1200 frames\0"))
        times.set_window(window);

    if (!core.loaded()) {
        ImGui::TextDisabled("Open a ROM to track core frame times.");
        return;
    }
    ImGui::TextWrapped("Core nominal rate %.2f FPS   Audio sample rate %.2f Hz", core.fps, core.sample_rate_hz());
    if (!times.size()) {
        ImGui::TextDisabled("Waiting for core frames.");
        return;
    }

    const auto stats = times.summarize();
    ImGui::TextWrapped("Core runtime %.2f ms   Average %.3f ms (%d/%d frames)",
                       stats.latest, stats.mean, times.size(), times.capacity());
    ImGui::TextWrapped("ROM minimum %.2f ms   Maximum %.2f ms", stats.minimum, stats.maximum);
    ImGui::TextWrapped("1st percentile %.2f ms   99th percentile %.2f ms", stats.p1, stats.p99);
    ImGui::PlotHistogram("##Core frame times", times.data(), times.size(), times.plot_offset(),
                         "Core runtime (ms)", 0.f, 50.f,
                         ImVec2(ImGui::GetContentRegionAvail().x, ImGui::GetTextLineHeight() * 5));
}

void draw_log_window(bool &open, Core &core, float peak_frontend_frame_ms) {
    if (!open)
        return;
    ui_prepare_window("Log", ImVec2(0.8f, 0.7f));
    if (ImGui::Begin("Log", &open)) {
        draw_frame_times(core, peak_frontend_frame_ms);
        ImGui::Separator();
        static bool auto_scroll = true;
        if (ImGui::Button("Clear"))
            clear_log();
        ImGui::SameLine();
        const bool auto_changed = ImGui::Checkbox("Auto-scroll", &auto_scroll);
        ImGui::SameLine();
        const bool scroll_down = ImGui::Button("Scroll to bottom");
        ImGui::TextUnformatted("Core: green info/debug, yellow warnings, red errors.");
        ImGui::Separator();
        if (ImGui::BeginChild("Messages", ImVec2(0, 0), false, ImGuiWindowFlags_HorizontalScrollbar)) {
            const bool follow = ImGui::GetScrollY() >= ImGui::GetScrollMaxY();
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
            for (const auto &entry : snapshot_log()) {
                if (entry.source == LogSource::Frontend)
                    continue;
                auto text = entry.text;
                while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
                    text.pop_back();
                ImGui::PushStyleColor(ImGuiCol_Text, log_message_color(entry));
                ImGui::TextUnformatted(text.c_str());
                ImGui::PopStyleColor();
            }
            ImGui::PopStyleVar();
            if (scroll_down || (auto_scroll && (follow || auto_changed)))
                ImGui::SetScrollHereY(1.0f);
        }
        ImGui::EndChild();
    }
    ImGui::End();
}

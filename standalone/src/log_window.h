#pragma once
#include "imgui.h"
#include "log.h"
class Core;
ImU32 log_message_color(const LogEntry &entry);
void draw_log_window(bool &open, Core &core, float peak_frontend_frame_ms);

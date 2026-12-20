#pragma once
// Dear ImGui configuration on Apple: the current context is per thread. The launcher can open over the running game,
// so two contexts are live at once on two threads (the main thread's launcher, the render thread's game overlay).
struct ImGuiContext;
extern thread_local ImGuiContext* XbeImGuiTLS;
#define GImGui XbeImGuiTLS

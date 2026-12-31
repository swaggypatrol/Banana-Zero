// Unit-test transport, NOT Streamline. Only built in the private validation folder.
// It calls real NGX SR from the public SL evaluation scope of the test application.
#include <windows.h>
#include <d3d12.h>
#include <cstdint>
#include <cstring>
#include <vector>
#include <sl.h>
using Run = void(*)();
static Run render;
extern "C" __declspec(dllexport) void FixtureRun(Run callback) { render = callback; }
static sl::Result TestEvaluate(sl::Feature, const sl::FrameToken&,
    const sl::BaseStructure**, uint32_t, sl::CommandBuffer*)
{
    if (render) render();
    return sl::Result::eOk;
}
static sl::Result TestTag(const sl::ViewportHandle&, const sl::ResourceTag*, uint32_t, sl::CommandBuffer*)
{ return sl::Result::eOk; }
static sl::Result TestFrameTag(const sl::FrameToken&, const sl::ViewportHandle&,
    const sl::ResourceTag*, uint32_t, sl::CommandBuffer*)
{ return sl::Result::eOk; }
extern "C" __declspec(dllexport) void* slGetPluginFunction(const char* name)
{
    if (!strcmp(name, "slEvaluateFeature")) return reinterpret_cast<void*>(&TestEvaluate);
    if (!strcmp(name, "slSetTagForFrame")) return reinterpret_cast<void*>(&TestFrameTag);
    if (!strcmp(name, "slSetTag")) return reinterpret_cast<void*>(&TestTag);
    return nullptr;
}

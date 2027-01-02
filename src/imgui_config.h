#pragma once

// The release overlay has no error callback, debug log or tooltip. Preserve
// evaluation and the recoverable early returns without embedding the messages.
// Leave all diagnostics enabled for debug builds.
#if defined(IMGUI_DISABLE_DEBUG_TOOLS) && defined(NDEBUG)
#define IM_ASSERT_USER_ERROR(expr, msg) do { (void)(expr); } while (0)
#define IM_ASSERT_USER_ERROR_RET(expr, msg) do { if (!(expr)) return; } while (0)
#define IM_ASSERT_USER_ERROR_RETV(expr, value, msg) do { if (!(expr)) return (value); } while (0)
#endif

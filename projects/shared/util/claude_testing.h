#pragma once

// Agent/automation testing capabilities: the --start-screen / --frames /
// --screenshot / --run-seconds command-line hooks, the screen autotest specs,
// the deterministic capture stepping and the developer test screen. All of it
// compiles ONLY in debug builds - release builds contain none of these hooks.
//
// DEF_CLAUDE_TESTING derives from _DEBUG automatically (user rule); never
// define it by hand in build files.
#ifdef _DEBUG
#define DEF_CLAUDE_TESTING
#endif
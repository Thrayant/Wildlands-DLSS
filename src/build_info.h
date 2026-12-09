#pragma once

// The build marker. BUMP THIS ON EVERY BUILD YOU ASK THE USER TO RUN.
//
// This is not ceremony. Roughly a third of "your fix didn't work" reports on the previous projects
// were a stale binary that never got copied. The first line of the log names the build; if it does
// not name the build you just made, stop and fix the deploy before reading anything else.
//
// WL-nnn, restarting at 001: a different game and a different binary, and carrying the Odyssey
// ODY-006 marker across would make a log line unreadable in exactly the way this marker exists to
// prevent. The build this was ported from is recorded in docs/ARCHITECTURE.md instead.
#define DLSSDX11_BUILD "WL-025"

#define DLSSDX11_NAME "Wildlands-DLSS"
#define DLSSDX11_DESCRIPTION "DLSS Super Resolution + Reflex for Ghost Recon Wildlands (native D3D11)"

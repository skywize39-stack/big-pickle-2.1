#pragma once
#include "core/diagnostics/Diagnostics.hpp"

// ------------------------------------------------------------------
//  Debug console + in-memory trace logging
//
//  Every existing DBGLOG call (startup, config, rage, doubletap, ESP /
//  PaintTraverse, night mode, ...) now goes into the Diagnostics ring buffer.
//  The buffer is dumped into csso_diag.log automatically on a crash, which is
//  what tells us which feature ran last after a game update.
//
//  CSSO_DEBUG_LOG=1 additionally creates a console and prints there live.
//  CSSO_DIAG_VERBOSE=1 additionally mirrors every trace line to the log file
//  (useful for non-crash diagnosis; off by default to avoid I/O in hot hooks).
// ------------------------------------------------------------------
#ifndef CSSO_DEBUG_LOG
#define CSSO_DEBUG_LOG 0
#endif

#ifndef CSSO_DIAG_VERBOSE
#define CSSO_DIAG_VERBOSE 0
#endif

#define DBGLOG( ... )       DIAG_TRACE( __VA_ARGS__ )
#define DBGLOG_WARN( ... )  Core::Diag::Log( Core::Diag::Level::Warn,  __FILE__, __LINE__, __VA_ARGS__ )
#define DBGLOG_ERROR( ... ) Core::Diag::Log( Core::Diag::Level::Error, __FILE__, __LINE__, __VA_ARGS__ )
#define DBGLOG_DEBUG( ... ) DIAG_TRACE( __VA_ARGS__ )

#pragma once

#include <cstdarg>

// ============================================================
//  Diagnostics.hpp — always-on, file-backed crash diagnostics
//
//  The old DBGLOG family was compiled out entirely in release, so after a
//  game update there was no way to tell which hook/feature died. This layer
//  keeps three independent channels:
//
//    1. csso_diag.log     — lifecycle / hook / interface results (always).
//    2. in-memory ring    — last 128 DBGLOG/TRACE lines, dumped on a crash.
//    3. stage slots       — "what was the last thing this thread was doing",
//                           updated by DIAG_STAGE guards without any I/O.
//
//  A fatal exception writes csso_crash_<time>.dmp next to the game exe (the
//  existing PDB in x64/Release is enough to resolve it) and appends the stage
//  slots + ring buffer to the log. Nothing here needs a console window.
// ============================================================

namespace Core
{
    namespace Diag
    {
        enum class Level
        {
            Trace,   // DBGLOG call sites, ring buffer only (file with CSSO_DIAG_VERBOSE)
            Info,
            Warn,
            Error,
            Fatal
        };

        // Safe to call more than once. Installed from DllMain before any hook.
        void Init();
        void Shutdown();
        void InstallCrashHandler();

        void Log( Level level, const char* file, int line, const char* fmt, ... );
        void VLog( Level level, const char* file, int line, const char* fmt, va_list args );

        // One line every 5s per call site, so a hung frame is still visible.
        void Heartbeat( const char* name );

        // Logs base address, file size and file timestamp of a loaded module.
        void LogModuleBuild( const char* moduleName );

        // Marks the current operation on this thread. No I/O, no allocation.
        class StageGuard
        {
        public:
            StageGuard( const char* fmt, ... );
            ~StageGuard();

            StageGuard( const StageGuard& ) = delete;
            StageGuard& operator=( const StageGuard& ) = delete;

        private:
            int m_slot;
        };
    }
} // namespace Core

#define DIAG_TRACE( ... )  Core::Diag::Log( Core::Diag::Level::Trace, __FILE__, __LINE__, __VA_ARGS__ )
#define DIAG_INFO( ... )   Core::Diag::Log( Core::Diag::Level::Info,  __FILE__, __LINE__, __VA_ARGS__ )
#define DIAG_WARN( ... )   Core::Diag::Log( Core::Diag::Level::Warn,  __FILE__, __LINE__, __VA_ARGS__ )
#define DIAG_ERROR( ... )  Core::Diag::Log( Core::Diag::Level::Error, __FILE__, __LINE__, __VA_ARGS__ )
#define DIAG_FATAL( ... )  Core::Diag::Log( Core::Diag::Level::Fatal, __FILE__, __LINE__, __VA_ARGS__ )

#define DIAG_CONCAT_IMPL( a, b ) a##b
#define DIAG_CONCAT( a, b )      DIAG_CONCAT_IMPL( a, b )
#define DIAG_STAGE( ... )  Core::Diag::StageGuard DIAG_CONCAT( diagStage_, __COUNTER__ )( __VA_ARGS__ )
#define DIAG_HEARTBEAT( n ) Core::Diag::Heartbeat( n )

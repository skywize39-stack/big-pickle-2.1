#include "core/diagnostics/Diagnostics.hpp"

#include <Windows.h>

// Only the enum/prototype is used; the DLL is loaded dynamically in the crash
// path so the cheat has no static dependency on dbghelp.lib.
#include <dbghelp.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>

extern HMODULE g_hModule;

#ifndef CSSO_DIAG_VERBOSE
#define CSSO_DIAG_VERBOSE 0
#endif

namespace
{
    constexpr int kRingSlots  = 128;
    constexpr int kStageSlots = 12;
    constexpr DWORD kHeartbeatMs = 5000;

    struct RingSlot
    {
        unsigned seq;
        char     text[ 400 ];
    };

    struct StageSlot
    {
        volatile LONG used;
        DWORD        tid;
        char         text[ 192 ];
    };

    struct HeartbeatSlot
    {
        const char*     name;
        ULONGLONG       last;
        unsigned long   count;
    };

    RingSlot     g_ring[ kRingSlots ];
    StageSlot    g_stages[ kStageSlots ];
    HeartbeatSlot g_heartbeats[ 4 ];

    std::atomic<unsigned> g_ringCursor{ 0 };
    std::atomic<unsigned> g_stageCursor{ 0 };
    std::atomic<bool>     g_inCrash{ false };

    INIT_ONCE        g_initOnce = INIT_ONCE_STATIC_INIT;
    CRITICAL_SECTION g_logLock;
    HANDLE           g_logFile = INVALID_HANDLE_VALUE;
    bool             g_ready   = false;

    LPTOP_LEVEL_EXCEPTION_FILTER g_previousFilter = nullptr;

    const char* LevelName( Core::Diag::Level level )
    {
        switch ( level )
        {
        case Core::Diag::Level::Trace: return "TRACE";
        case Core::Diag::Level::Info:  return "INFO ";
        case Core::Diag::Level::Warn:  return "WARN ";
        case Core::Diag::Level::Error: return "ERROR";
        case Core::Diag::Level::Fatal: return "FATAL";
        }
        return "?????";
    }

    void BuildLogPath( char* out, size_t size, const char* name )
    {
        HMODULE self = g_hModule;
        if ( !self )
            GetModuleHandleExA( GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                reinterpret_cast<LPCSTR>( &Core::Diag::Init ), &self );

        char path[ MAX_PATH ]{};
        GetModuleFileNameA( self, path, MAX_PATH );
        path[ MAX_PATH - 1 ] = 0;

        char* slash = std::strrchr( path, '\\' );
        if ( !slash ) slash = std::strrchr( path, '/' );
        if ( slash ) *( slash + 1 ) = 0; else path[ 0 ] = 0;

        _snprintf_s( out, size, _TRUNCATE, "%s%s", path, name );
    }

    BOOL CALLBACK InitOnceCallback( PINIT_ONCE, PVOID, PVOID* )
    {
        InitializeCriticalSection( &g_logLock );

        char path[ MAX_PATH ]{};
        BuildLogPath( path, sizeof( path ), "csso_diag.log" );

        // Fresh file per process: no unbounded growth across injections.
        g_logFile = CreateFileA( path, GENERIC_WRITE,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                 CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr );
        g_ready = g_logFile != INVALID_HANDLE_VALUE;
        return TRUE;
    }

    void EnsureInit()
    {
        InitOnceExecuteOnce( &g_initOnce, InitOnceCallback, nullptr, nullptr );
    }

    void WriteRaw( const char* text, size_t len )
    {
        if ( g_logFile == INVALID_HANDLE_VALUE )
            return;
        DWORD written = 0;
        WriteFile( g_logFile, text, static_cast<DWORD>( len ), &written, nullptr );
    }

    void RingPush( const char* line )
    {
        const unsigned n = g_ringCursor.fetch_add( 1 ) + 1;
        RingSlot& slot = g_ring[ n % kRingSlots ];
        slot.seq = n;
        _snprintf_s( slot.text, sizeof( slot.text ), _TRUNCATE, "%s", line );
    }

    void DumpRingAndStages()
    {
        // Deliberately best-effort and lock-free: the crashing thread may have
        // died while holding another lock. A torn line is still better than none.
        DIAG_FATAL( "--- last stages ---" );
        for ( const StageSlot& s : g_stages )
        {
            if ( !s.used || !s.text[ 0 ] )
                continue;
            DIAG_FATAL( "  thread %5lu: %s", s.tid, s.text );
        }

        const unsigned end = g_ringCursor.load();
        const unsigned from = end > kRingSlots ? end - kRingSlots : 0;
        DIAG_FATAL( "--- last %u trace lines ---", end - from );
        for ( unsigned i = from; i < end; ++i )
        {
            const RingSlot& s = g_ring[ i % kRingSlots ];
            if ( s.seq == i && s.text[ 0 ] )
                WriteRaw( s.text, std::strlen( s.text ) );
        }
        DIAG_FATAL( "--- end ---" );
        if ( g_logFile != INVALID_HANDLE_VALUE )
            FlushFileBuffers( g_logFile );
    }

    using MiniDumpWriteDumpFn = BOOL( WINAPI* )(
        HANDLE, DWORD, HANDLE, MINIDUMP_TYPE,
        const PMINIDUMP_EXCEPTION_INFORMATION,
        const PMINIDUMP_USER_STREAM_INFORMATION,
        const PMINIDUMP_CALLBACK_INFORMATION );

    void WriteMiniDump( EXCEPTION_POINTERS* ep )
    {
        HMODULE dbghelp = LoadLibraryA( "dbghelp.dll" );
        if ( !dbghelp )
        {
            DIAG_ERROR( "minidump: dbghelp.dll unavailable" );
            return;
        }

        auto fn = reinterpret_cast<MiniDumpWriteDumpFn>(
            GetProcAddress( dbghelp, "MiniDumpWriteDump" ) );
        if ( !fn )
        {
            DIAG_ERROR( "minidump: MiniDumpWriteDump export missing" );
            FreeLibrary( dbghelp );
            return;
        }

        char path[ MAX_PATH ]{};
        BuildLogPath( path, sizeof( path ), "csso_crash.dmp" );
        HANDLE file = CreateFileA( path, GENERIC_WRITE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                   CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr );
        if ( file == INVALID_HANDLE_VALUE )
        {
            DIAG_ERROR( "minidump: cannot create %s (err=%lu)", path, GetLastError() );
            FreeLibrary( dbghelp );
            return;
        }

        MINIDUMP_EXCEPTION_INFORMATION info{};
        info.ThreadId          = GetCurrentThreadId();
        info.ExceptionPointers = ep;
        info.ClientPointers    = FALSE;

        const MINIDUMP_TYPE type = static_cast<MINIDUMP_TYPE>(
            MiniDumpNormal | MiniDumpWithThreadInfo | MiniDumpWithProcessThreadData );

        const BOOL ok = fn( GetCurrentProcess(), GetCurrentProcessId(), file,
                            type, ep ? &info : nullptr, nullptr, nullptr );
        CloseHandle( file );
        FreeLibrary( dbghelp );
        DIAG_INFO( "minidump %s: %s", path, ok ? "OK" : "FAILED" );
    }

    void LogModuleRange( HMODULE mod, uintptr_t addr )
    {
        char name[ MAX_PATH ]{};
        if ( !GetModuleHandleExA( GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                  GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                  reinterpret_cast<LPCSTR>( addr ), &mod ) )
        {
            DIAG_FATAL( "  address %p: module lookup failed", reinterpret_cast<void*>( addr ) );
            return;
        }
        GetModuleFileNameA( mod, name, MAX_PATH );
        const char* base = std::strrchr( name, '\\' );
        base = base ? base + 1 : name;
        DIAG_FATAL( "  address %p in %s (base=%p, offset=0x%llX)",
                    reinterpret_cast<void*>( addr ), base, reinterpret_cast<void*>( mod ),
                    static_cast<unsigned long long>( addr - reinterpret_cast<uintptr_t>( mod ) ) );
    }

    LONG CALLBACK CrashFilter( EXCEPTION_POINTERS* ep )
    {
        EnsureInit();
        g_inCrash.store( true, std::memory_order_relaxed );

        if ( !ep || !ep->ExceptionRecord )
        {
            DIAG_FATAL( "CRASH: no EXCEPTION_POINTERS" );
            DumpRingAndStages();
            WriteMiniDump( nullptr );
            return g_previousFilter ? g_previousFilter( ep ) : EXCEPTION_EXECUTE_HANDLER;
        }

        const EXCEPTION_RECORD* rec = ep->ExceptionRecord;
        const uintptr_t addr = reinterpret_cast<uintptr_t>( rec->ExceptionAddress );
        DIAG_FATAL( "CRASH tid=%lu code=0x%08X flags=0x%08X address=%p",
                    GetCurrentThreadId(), rec->ExceptionCode, rec->ExceptionFlags,
                    rec->ExceptionAddress );

        if ( rec->NumberParameters >= 2 &&
             ( rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION ||
               rec->ExceptionCode == EXCEPTION_IN_PAGE_ERROR ) )
        {
            DIAG_FATAL( "  access violation: %s address 0x%llX",
                        rec->ExceptionInformation[ 0 ] ? "write" : "read",
                        static_cast<unsigned long long>( rec->ExceptionInformation[ 1 ] ) );
        }
        LogModuleRange( nullptr, addr );

#ifdef _WIN64
        const CONTEXT* ctx = ep->ContextRecord;
        if ( ctx )
        {
            DIAG_FATAL( "  RIP=%016llX RSP=%016llX RBP=%016llX",
                        static_cast<unsigned long long>( ctx->Rip ),
                        static_cast<unsigned long long>( ctx->Rsp ),
                        static_cast<unsigned long long>( ctx->Rbp ) );
            DIAG_FATAL( "  RAX=%016llX RBX=%016llX RCX=%016llX RDX=%016llX",
                        static_cast<unsigned long long>( ctx->Rax ),
                        static_cast<unsigned long long>( ctx->Rbx ),
                        static_cast<unsigned long long>( ctx->Rcx ),
                        static_cast<unsigned long long>( ctx->Rdx ) );
        }
#else
        const CONTEXT* ctx = ep->ContextRecord;
        if ( ctx )
            DIAG_FATAL( "  EIP=%08X ESP=%08X EBP=%08X", ctx->Eip, ctx->Esp, ctx->Ebp );
#endif

        DumpRingAndStages();
        WriteMiniDump( ep );

        // Let the game's own handler run after ours so behaviour stays intact.
        return g_previousFilter ? g_previousFilter( ep ) : EXCEPTION_EXECUTE_HANDLER;
    }

    void CALLBACK TerminateHandler()
    {
        g_inCrash.store( true, std::memory_order_relaxed );
        DIAG_FATAL( "CRASH: std::terminate called" );
        DumpRingAndStages();
        WriteMiniDump( nullptr );
        std::abort();
    }
} // namespace

namespace Core
{
    namespace Diag
    {
        void Init()
        {
            EnsureInit();
        }

        void Shutdown()
        {
            if ( g_logFile != INVALID_HANDLE_VALUE )
            {
                FlushFileBuffers( g_logFile );
                CloseHandle( g_logFile );
                g_logFile = INVALID_HANDLE_VALUE;
            }
            if ( g_ready )
            {
                DeleteCriticalSection( &g_logLock );
                g_ready = false;
            }
        }

        void InstallCrashHandler()
        {
            EnsureInit();
            if ( !g_previousFilter )
                g_previousFilter = SetUnhandledExceptionFilter( &CrashFilter );
            std::set_terminate( &TerminateHandler );
            DIAG_INFO( "crash handler installed (log=%s)",
                       g_logFile != INVALID_HANDLE_VALUE ? "OK" : "UNAVAILABLE" );
        }

        void Log( Level level, const char* file, int line, const char* fmt, ... )
        {
            va_list args;
            va_start( args, fmt );
            VLog( level, file, line, fmt, args );
            va_end( args );
        }

        void VLog( Level level, const char* file, int line, const char* fmt, va_list args )
        {
            EnsureInit();

            char body[ 1024 ]{};
            vsnprintf_s( body, sizeof( body ), _TRUNCATE, fmt, args );
            size_t len = std::strlen( body );
            while ( len && ( body[ len - 1 ] == '\n' || body[ len - 1 ] == '\r' ) )
                body[ --len ] = 0;

            const char* slash = file ? std::strrchr( file, '\\' ) : nullptr;
            if ( !slash && file ) slash = std::strrchr( file, '/' );
            const char* shortFile = slash ? slash + 1 : ( file ? file : "?" );

            SYSTEMTIME st{};
            GetLocalTime( &st );
            char lineBuf[ 1536 ]{};
            _snprintf_s( lineBuf, sizeof( lineBuf ), _TRUNCATE,
                         "%02u:%02u:%02u.%03u [tid %5lu][%-5s][%s:%d] %s\n",
                         st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                         GetCurrentThreadId(), LevelName( level ), shortFile, line, body );

            // Always in the ring (cheap, lock-free) — this is what a crash dumps.
            RingPush( lineBuf );

            if ( level != Level::Trace || CSSO_DIAG_VERBOSE )
            {
                if ( g_inCrash.load( std::memory_order_relaxed ) )
                {
                    WriteRaw( lineBuf, std::strlen( lineBuf ) );
                    if ( g_logFile != INVALID_HANDLE_VALUE )
                        FlushFileBuffers( g_logFile );
                }
                else
                {
                    EnterCriticalSection( &g_logLock );
                    WriteRaw( lineBuf, std::strlen( lineBuf ) );
                    // Flush only warnings/errors: flushing every Info line
                    // costs a disk sync per log entry and tanks in-game FPS.
                    if ( level >= Level::Warn && g_logFile != INVALID_HANDLE_VALUE )
                        FlushFileBuffers( g_logFile );
                    LeaveCriticalSection( &g_logLock );
                }
            }

#if CSSO_DEBUG_LOG
            std::printf( "%s", lineBuf );
            std::fflush( stdout );
#else
            (void)lineBuf;
#endif
        }

        void Heartbeat( const char* name )
        {
            EnsureInit();
            const ULONGLONG now = GetTickCount64();

            EnterCriticalSection( &g_logLock );
            HeartbeatSlot* slot = nullptr;
            for ( auto& h : g_heartbeats )
                if ( h.name == name ) { slot = &h; break; }
            if ( !slot )
                for ( auto& h : g_heartbeats )
                    if ( !h.name ) { slot = &h; break; }

            if ( slot )
            {
                if ( !slot->name )
                {
                    slot->name  = name;
                    slot->last  = now;
                    slot->count = 0;
                }
                ++slot->count;
                if ( now - slot->last >= kHeartbeatMs )
                {
                    const unsigned long count = slot->count;
                    slot->count = 0;
                    slot->last  = now;
                    LeaveCriticalSection( &g_logLock );
                    Log( Level::Info, __FILE__, __LINE__,
                         "heartbeat %s: %lu iterations (%.1f/s)",
                         name, count, static_cast<double>( count ) * 1000.0 /
                         static_cast<double>( kHeartbeatMs ) );
                    return;
                }
            }
            LeaveCriticalSection( &g_logLock );
        }

        void LogModuleBuild( const char* moduleName )
        {
            HMODULE mod = GetModuleHandleA( moduleName );
            if ( !mod )
            {
                DIAG_WARN( "module %s: not loaded", moduleName );
                return;
            }

            char path[ MAX_PATH ]{};
            GetModuleFileNameA( mod, path, MAX_PATH );
            WIN32_FILE_ATTRIBUTE_DATA attrs{};
            if ( !GetFileAttributesExA( path, GetFileExInfoStandard, &attrs ) )
            {
                DIAG_WARN( "module %s: cannot stat %s", moduleName, path );
                return;
            }

            SYSTEMTIME st{};
            FileTimeToSystemTime( &attrs.ftLastWriteTime, &st );
            DIAG_INFO( "build %-20s base=%p size=%lu bytes filetime=%04u-%02u-%02u %02u:%02u:%02u UTC",
                       moduleName, reinterpret_cast<void*>( mod ), attrs.nFileSizeLow,
                       st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond );
        }

        StageGuard::StageGuard( const char* fmt, ... )
            : m_slot( -1 )
        {
            const unsigned n = g_stageCursor.fetch_add( 1 ) + 1;
            m_slot = static_cast<int>( n % kStageSlots );
            StageSlot& slot = g_stages[ m_slot ];
            slot.used = 0;

            va_list args;
            va_start( args, fmt );
            vsnprintf_s( slot.text, sizeof( slot.text ), _TRUNCATE, fmt, args );
            va_end( args );

            slot.tid  = GetCurrentThreadId();
            slot.used = 1;
        }

        StageGuard::~StageGuard()
        {
            if ( m_slot >= 0 )
                g_stages[ m_slot ].used = 0;
        }
    }
} // namespace Core

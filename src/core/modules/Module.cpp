#include "core/modules/Module.hpp"
#include "core/diagnostics/Diagnostics.hpp"
#include "sdk/SDK.hpp"

#include <algorithm>

namespace
{
    const char* EventName( Modules::HookEvent event )
    {
        switch ( event )
        {
        case Modules::HookEvent::Load:              return "Load";
        case Modules::HookEvent::Unload:            return "Unload";
        case Modules::HookEvent::CreateMove:        return "CreateMove";
        case Modules::HookEvent::FrameRenderEnd:    return "FrameRenderEnd";
        case Modules::HookEvent::Update:            return "Update";
        case Modules::HookEvent::Render:            return "Render";
        case Modules::HookEvent::Reset:             return "Reset";
        case Modules::HookEvent::FrameStageNotify:  return "FrameStageNotify";
        }
        return "Unknown";
    }
} // namespace

namespace Modules
{
    void CallbackRegistry::Register(HookEvent event, std::function<void()> fn, int priority)
    {
        if ( !fn )
            return;
        const std::size_t idx = static_cast<std::size_t>( event );
        if ( idx >= 8 )
            return;
        m_entries[idx].push_back( { priority, std::move( fn ) } );
        std::sort( m_entries[idx].begin(), m_entries[idx].end(),
                   []( const CallbackEntry& a, const CallbackEntry& b )
                   {
                       return a.priority < b.priority;
                   } );
    }

    void CallbackRegistry::Clear(HookEvent event)
    {
        const std::size_t idx = static_cast<std::size_t>( event );
        if ( idx < 8 )
            m_entries[idx].clear();
    }

    void CallbackRegistry::ClearAll()
    {
        for ( auto& v : m_entries )
            v.clear();
    }

    void CallbackRegistry::Invoke(HookEvent event) const
    {
        const std::size_t idx = static_cast<std::size_t>( event );
        if ( idx >= 8 )
            return;
        DIAG_STAGE( "callback:%s", EventName( event ) );
        for ( const auto& e : m_entries[idx] )
        {
            if ( e.fn )
                e.fn();
        }
    }

    ModuleManager& ModuleManager::Instance()
    {
        static ModuleManager instance;
        return instance;
    }

    void ModuleManager::Register(ModulePtr module)
    {
        if ( !module )
            return;
        std::lock_guard<std::mutex> lock( m_mutex );
        m_modules.push_back( std::move( module ) );
        m_sorted = false;
    }

    void ModuleManager::Unregister(const std::string& name)
    {
        std::lock_guard<std::mutex> lock( m_mutex );
        m_modules.erase(
            std::remove_if( m_modules.begin(), m_modules.end(),
                            [ &name ]( const ModulePtr& m )
                            {
                                return m && m->GetName() == name;
                            } ),
            m_modules.end() );
    }

    void ModuleManager::SetModuleEnabled(const std::string& name, bool enabled)
    {
        for ( auto& m : m_modules )
        {
            if ( m && m->GetName() == name )
            {
                m->SetEnabled(enabled);
                return;
            }
        }
    }

    void ModuleManager::Clear()
    {
        std::lock_guard<std::mutex> lock( m_mutex );
        m_modules.clear();
        m_sorted = false;
    }

    void ModuleManager::SortModules()
    {
        if ( m_sorted )
            return;
        std::stable_sort( m_modules.begin(), m_modules.end(),
                          []( const ModulePtr& a, const ModulePtr& b )
                          {
                              if ( !a ) return false;
                              if ( !b ) return true;
                              return a->GetPriority() < b->GetPriority();
                          } );
        m_sorted = true;
    }

    void ModuleManager::LoadAll()
    {
        std::lock_guard<std::mutex> lock( m_mutex );
        SortModules();
        DIAG_INFO( "modules: LoadAll (%zu modules)", m_modules.size() );
        for ( auto& m : m_modules )
        {
            if ( m && m->IsEnabled() )
            {
                DIAG_STAGE( "module:%s:OnLoad", m->GetName() );
                DIAG_INFO( "modules: loading %s", m->GetName() );
                m->OnLoad();
            }
        }
        DIAG_STAGE( "callbacks:Load" );
        m_callbacks.Invoke( HookEvent::Load );
    }

    void ModuleManager::UnloadAll()
    {
        std::lock_guard<std::mutex> lock( m_mutex );
        DIAG_INFO( "modules: UnloadAll (%zu modules)", m_modules.size() );
        for ( auto it = m_modules.rbegin(); it != m_modules.rend(); ++it )
        {
            if ( *it && (*it)->IsEnabled() )
            {
                DIAG_STAGE( "module:%s:OnUnload", (*it)->GetName() );
                (*it)->OnUnload();
            }
        }
        DIAG_STAGE( "callbacks:Unload" );
        m_callbacks.Invoke( HookEvent::Unload );
    }

    void ModuleManager::DispatchCreateMove(SDK::CUserCmd* cmd, SDK::C_BaseEntity* local)
    {
        std::lock_guard<std::mutex> lock( m_mutex );
        SortModules();
        DIAG_STAGE( "callbacks:CreateMove" );
        m_callbacks.Invoke( HookEvent::CreateMove );
        for ( auto& m : m_modules )
        {
            if ( m && m->IsEnabled() )
            {
                DIAG_STAGE( "module:%s:OnCreateMove", m->GetName() );
                m->OnCreateMove( cmd, local );
            }
        }
    }

    void ModuleManager::DispatchFrameRenderEnd()
    {
        std::lock_guard<std::mutex> lock( m_mutex );
        SortModules();
        DIAG_STAGE( "callbacks:FrameRenderEnd" );
        m_callbacks.Invoke( HookEvent::FrameRenderEnd );
        for ( auto& m : m_modules )
        {
            if ( m && m->IsEnabled() )
            {
                DIAG_STAGE( "module:%s:OnFrameRenderEnd", m->GetName() );
                m->OnFrameRenderEnd();
            }
        }
    }

    void ModuleManager::DispatchUpdate()
    {
        std::lock_guard<std::mutex> lock( m_mutex );
        SortModules();
        DIAG_STAGE( "callbacks:Update" );
        m_callbacks.Invoke( HookEvent::Update );
        for ( auto& m : m_modules )
        {
            if ( m && m->IsEnabled() )
            {
                DIAG_STAGE( "module:%s:OnUpdate", m->GetName() );
                m->OnUpdate();
            }
        }
    }

    void ModuleManager::DispatchRender()
    {
        std::lock_guard<std::mutex> lock( m_mutex );
        SortModules();
        DIAG_STAGE( "callbacks:Render" );
        m_callbacks.Invoke( HookEvent::Render );
        for ( auto& m : m_modules )
        {
            if ( m && m->IsEnabled() )
            {
                DIAG_STAGE( "module:%s:OnRender", m->GetName() );
                m->OnRender();
            }
        }
    }

    void ModuleManager::DispatchReset()
    {
        std::lock_guard<std::mutex> lock( m_mutex );
        SortModules();
        DIAG_STAGE( "callbacks:Reset" );
        m_callbacks.Invoke( HookEvent::Reset );
        for ( auto& m : m_modules )
        {
            if ( m && m->IsEnabled() )
            {
                DIAG_STAGE( "module:%s:OnReset", m->GetName() );
                m->OnReset();
            }
        }
    }

    void ModuleManager::DispatchFrameStageNotify(int stage)
    {
        std::lock_guard<std::mutex> lock( m_mutex );
        SortModules();
        DIAG_STAGE( "callbacks:FrameStageNotify" );
        m_callbacks.Invoke( HookEvent::FrameStageNotify );
        for ( auto& m : m_modules )
        {
            if ( m && m->IsEnabled() )
            {
                DIAG_STAGE( "module:%s:OnFrameStageNotify", m->GetName() );
                m->OnFrameStageNotify( stage );
            }
        }
    }

    Module* ModuleManager::GetModule(const std::string& name)
    {
        for ( auto& m : m_modules )
        {
            if ( m && m->GetName() == name )
                return m.get();
        }
        return nullptr;
    }
} // namespace Modules

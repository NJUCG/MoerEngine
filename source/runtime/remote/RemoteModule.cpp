#include "remote/RemoteModule.h"

#include "log/LogSystem.h"
#include "remote/service/RemoteScriptService.h"
#include "remote/transport/http/RemoteHttpServer.h"
#include "remote/transport/ws/RemoteWebSocketServer.h"

namespace Moer::remote {

namespace {

class RemoteModuleControllerBridge final : public IRemoteModuleControllerBridge {
public:
    explicit RemoteModuleControllerBridge(RemoteModule& module) : m_module(module) {}

    bool IsEnabled() const override {
        return m_module.IsEnabled();
    }

    bool IsRunning() const override {
        return m_module.IsRunning();
    }

    bool SetEnabled(bool enabled) override {
        return m_module.SetEnabled(enabled);
    }

    RemoteConfig GetConfigSnapshot() const override {
        return m_module.GetConfig();
    }

private:
    RemoteModule& m_module;
};

} // namespace

RemoteModule::RemoteModule(RemoteConfig config, RemoteSubmitScriptExecutionFn submit_fn) :
    m_config(std::move(config)),
    m_controller_bridge(MakeShared<RemoteModuleControllerBridge>(*this)) {
    if (submit_fn) {
        m_script_service = MakeUnique<RemoteScriptService>(std::move(submit_fn), m_registry, m_event_hub);
    }
}

RemoteModule::~RemoteModule() {
    Stop();
    m_controller_bridge.reset();
}

bool RemoteModule::SetEnabled(bool enabled) {
    if (!enabled) {
        if (!m_config.enable && !IsRunning()) {
            LOG_INFO("RemoteModule disable request ignored: already disabled.");
            return true;
        }

        Stop();
        m_config.enable = false;
        LOG_INFO("RemoteModule disabled.");
        return true;
    }

    if (IsRunning()) {
        m_config.enable = true;
        LOG_INFO("RemoteModule enable request ignored: already enabled.");
        return true;
    }

    m_config.enable = true;
    if (!Start()) {
        m_config.enable = false;
        LOG_ERROR("RemoteModule enable failed.");
        return false;
    }

    LOG_INFO("RemoteModule enabled.");
    return true;
}

bool RemoteModule::Start() {
    if (IsRunning()) {
        return true;
    }

    if (!m_config.enable || !m_script_service) {
        return false;
    }

    // Publish only a complete pair. Both destructors stop their transport on failure.
    auto http = MakeUnique<RemoteHttpServer>(m_config, *m_script_service);
    if (!http->Start()) {
        return false;
    }
    auto ws = MakeUnique<RemoteWebSocketServer>(m_config, m_event_hub);
    if (!ws->Start()) {
        return false;
    }

    m_http_server = std::move(http);
    m_ws_server   = std::move(ws);
    return true;
}

void RemoteModule::Stop() {
    m_ws_server.reset();
    m_http_server.reset();
}

bool RemoteModule::IsEnabled() const {
    return m_config.enable;
}

bool RemoteModule::IsRunning() const {
    return m_http_server && m_ws_server;
}

const RemoteConfig& RemoteModule::GetConfig() const {
    return m_config;
}

RemoteModuleController RemoteModule::GetController() const {
    return RemoteModuleController(m_controller_bridge);
}

} // namespace Moer::remote
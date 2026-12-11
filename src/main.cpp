// Pre-include standard headers before `#define private public` below so
// libstdc++ headers pulled in transitively by Hyprland aren't affected.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <ranges>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <drm_fourcc.h>
#include <hyprlang.hpp>
#include <hyprutils/math/Box.hpp>
#include <hyprutils/math/Region.hpp>
#include <hyprutils/memory/SharedPtr.hpp>
#include <hyprutils/utils/ScopeGuard.hpp>

// Expose Hyprland internal fields required to inspect pending screenshare frames
// and perform a synchronous offscreen clean render pass without hooking every frame.
#define private public
#define protected public
#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/config/values/types/BoolValue.hpp>
#include <hyprland/src/desktop/view/LayerSurface.hpp>
#include <hyprland/src/desktop/view/Window.hpp>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/helpers/Monitor.hpp>
#include <hyprland/src/helpers/MonitorResources.hpp>
#include <hyprland/src/helpers/cm/ColorManagement.hpp>
#include <hyprland/src/helpers/math/Math.hpp>
#include <hyprland/src/helpers/time/Time.hpp>
#include <hyprland/src/managers/PointerManager.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>
#include <hyprland/src/managers/screenshare/ScreenshareManager.hpp>
#include <hyprland/src/plugins/PluginAPI.hpp>
#include <hyprland/src/protocols/ColorManagement.hpp>
#include <hyprland/src/render/Framebuffer.hpp>
#include <hyprland/src/render/OpenGL.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/render/pass/TexPassElement.hpp>
#undef private
#undef protected

using namespace Hyprutils::Utils;

namespace {

    constexpr auto PLUGIN_NAME    = "invisishare";
    constexpr auto PLUGIN_DESC    = "True invisible exclusion for Hyprland's no_screen_share rule (no black privacy box)";
    constexpr auto PLUGIN_AUTHOR  = "Pras2005";
    constexpr auto PLUGIN_VERSION = "1.0.0";

    using OnOutputCommitFn     = void (*)(Screenshare::CScreenshareManager*, PHLMONITOR);
    using FrameRenderMonitorFn = void (*)(Screenshare::CScreenshareFrame*);

    struct SCleanFramebuffer {
        SP<Render::IFramebuffer> fb;
        DRMFormat                format = DRM_FORMAT_INVALID;
    };

    struct SSavedLayerSlot {
        size_t   layerIdx = 0;
        size_t   elemIdx  = 0;
        PHLLSREF ref;
    };

    struct SPluginState {
        HANDLE                                         handle                 = nullptr;
        CFunctionHook*                                 onOutputCommitHook     = nullptr;
        CFunctionHook*                                 frameRenderMonitorHook = nullptr;
        SP<Config::Values::CBoolValue>                 enabledConfig;
        CHyprSignalListener                            monitorRemovedListener;
        std::unordered_map<MONITORID, SCleanFramebuffer> cleanFBs;
        PHLMONITOR                                     cleanReadyMonitor;
    };

    inline SPluginState g_state;

    // ── Policy & Detection ───────────────────────────────────────────────────

    bool isPluginEnabled() {
        return !g_state.enabledConfig || g_state.enabledConfig->value();
    }

    bool isMonitorOrRegionShare(Screenshare::eScreenshareType type) {
        return type == Screenshare::SHARE_MONITOR || type == Screenshare::SHARE_REGION;
    }

    bool isWindowProtected(const PHLWINDOW& window) {
        return window && window->m_ruleApplicator && window->m_ruleApplicator->noScreenShare().valueOrDefault();
    }

    bool isLayerProtected(const PHLLS& layer) {
        return layer && layer->m_ruleApplicator && layer->m_ruleApplicator->noScreenShare().valueOrDefault();
    }

    bool hasPendingMonitorOrRegionFrame(Screenshare::CScreenshareManager* mgr, const PHLMONITOR& mon) {
        if (!mgr || !mon)
            return false;

        for (const auto& frame : mgr->m_pendingFrames) {
            if (frame.expired() || !frame->m_shared || frame->done())
                continue;
            if (frame->m_session.expired() || frame->m_session->monitor() != mon)
                continue;
            if (isMonitorOrRegionShare(frame->m_session->m_type))
                return true;
        }

        return false;
    }

    bool hasProtectedContentOnMonitor(const PHLMONITOR& mon) {
        if (!mon || !g_pCompositor || !g_pHyprRenderer)
            return false;

        for (const auto& window : g_pCompositor->m_windows) {
            if (!isWindowProtected(window))
                continue;
            if (window->isHidden() && !window->m_fadingOut)
                continue;
            if (window->m_fadingOut) {
                if (window->m_monitor == mon)
                    return true;
                continue;
            }
            if (g_pHyprRenderer->shouldRenderWindow(window, mon))
                return true;
        }

        for (const auto& layer : g_pCompositor->m_layers) {
            if (!isLayerProtected(layer) || layer->m_monitor != mon)
                continue;
            if (layer->visible() || layer->m_fadingOut)
                return true;
        }

        return false;
    }

    // ── Offscreen Clean Rendering ────────────────────────────────────────────

    SP<Render::IFramebuffer> ensureCleanFramebuffer(const PHLMONITOR& mon) {
        const DRMFormat format = mon->m_activeMonitorRule.m_enable10bit ? DRM_FORMAT_XRGB2101010 : DRM_FORMAT_XRGB8888;
        auto&           entry  = g_state.cleanFBs[mon->m_id];

        if (!entry.fb)
            entry.fb = g_pHyprRenderer->createFB(std::format("InvisiShare clean FB {}", mon->m_name));

        if (!entry.fb)
            return nullptr;

        if (!entry.fb->isAllocated() || entry.fb->m_size != mon->m_pixelSize || entry.format != format) {
            entry.fb->alloc(mon->m_pixelSize.x, mon->m_pixelSize.y, format);
            entry.format = format;
        }

        if (!entry.fb->isAllocated())
            return nullptr;

        const auto desc = (mon->resources() && mon->resources()->m_imageDescription) ? mon->resources()->m_imageDescription :
                                                                                        NColorManagement::DEFAULT_SRGB_IMAGE_DESCRIPTION;
        entry.fb->setImageDescription(desc);
        return entry.fb;
    }

    bool renderCleanMonitorFB(const PHLMONITOR& mon) {
        if (!mon || !g_pHyprRenderer || !g_pCompositor || mon->m_pixelSize.x < 1 || mon->m_pixelSize.y < 1)
            return false;

        if (mon->isMirror())
            return false;

        const auto fb = ensureCleanFramebuffer(mon);
        if (!fb)
            return false;

        CRegion fullDamage = {0.0, 0.0, mon->m_transformedSize.x, mon->m_transformedSize.y};
        if (!g_pHyprRenderer->beginRender(mon, fullDamage, Render::RENDER_MODE_FULL_FAKE, nullptr, fb, false))
            return false;

        // Temporarily mask protected windows and layer surfaces during this synchronous
        // offscreen render pass. This avoids hooking renderWindow/renderLayer globally,
        // keeping normal compositor frames at zero overhead.
        std::vector<std::pair<PHLWINDOW, bool>> savedWindowHidden;
        for (const auto& window : g_pCompositor->m_windows) {
            if (isWindowProtected(window) && !window->m_hidden) {
                savedWindowHidden.emplace_back(window, window->m_hidden);
                window->m_hidden = true;
            }
        }

        std::vector<SSavedLayerSlot> savedLayerSlots;
        for (size_t li = 0; li < mon->m_layerSurfaceLayers.size(); ++li) {
            auto& layerVec = mon->m_layerSurfaceLayers[li];
            for (size_t ei = 0; ei < layerVec.size(); ++ei) {
                if (isLayerProtected(layerVec[ei].lock())) {
                    savedLayerSlots.push_back({li, ei, layerVec[ei]});
                    layerVec[ei].reset();
                }
            }
        }

        const bool oldBlockFeedback              = g_pHyprRenderer->m_bBlockSurfaceFeedback;
        g_pHyprRenderer->m_bBlockSurfaceFeedback = true;

        CScopeGuard restoreGuard([&]() {
            for (const auto& [window, wasHidden] : savedWindowHidden) {
                if (window)
                    window->m_hidden = wasHidden;
            }
            for (const auto& slot : savedLayerSlots) {
                if (slot.layerIdx < mon->m_layerSurfaceLayers.size() && slot.elemIdx < mon->m_layerSurfaceLayers[slot.layerIdx].size())
                    mon->m_layerSurfaceLayers[slot.layerIdx][slot.elemIdx] = slot.ref;
            }
            if (g_pHyprRenderer)
                g_pHyprRenderer->m_bBlockSurfaceFeedback = oldBlockFeedback;
        });

        g_pHyprRenderer->m_renderData.blockScreenShader = true;

        const auto now       = Time::steadyNow();
        const CBox renderBox = {0.0, 0.0, mon->m_pixelSize.x, mon->m_pixelSize.y};

        g_pHyprRenderer->renderWorkspace(mon, mon->m_activeWorkspace, now, renderBox);
        g_pHyprRenderer->renderLockscreen(mon, now, renderBox);
        g_pHyprRenderer->endRender();

        return fb->getTexture() != nullptr;
    }

    // ── Screenshare Pipeline Hooks ───────────────────────────────────────────

    void callOriginalOnOutputCommit(Screenshare::CScreenshareManager* self, PHLMONITOR monitor) {
        reinterpret_cast<OnOutputCommitFn>(g_state.onOutputCommitHook->m_original)(self, monitor);
    }

    void callOriginalFrameRenderMonitor(Screenshare::CScreenshareFrame* self) {
        reinterpret_cast<FrameRenderMonitorFn>(g_state.frameRenderMonitorHook->m_original)(self);
    }

    SP<Render::ITexture> resolveCleanTexture(Screenshare::CScreenshareFrame* self) {
        if (!isPluginEnabled() || !self || self->done() || self->m_session.expired())
            return nullptr;

        if (!isMonitorOrRegionShare(self->m_session->m_type))
            return nullptr;

        const auto monitor = self->m_session->monitor();
        if (!monitor || monitor != g_state.cleanReadyMonitor)
            return nullptr;

        const auto it = g_state.cleanFBs.find(monitor->m_id);
        if (it == g_state.cleanFBs.end() || !it->second.fb)
            return nullptr;

        return it->second.fb->getTexture();
    }

    void hkOnOutputCommit(Screenshare::CScreenshareManager* self, PHLMONITOR monitor) {
        CScopeGuard clearReady([]() { g_state.cleanReadyMonitor.reset(); });

        if (isPluginEnabled() && monitor && hasPendingMonitorOrRegionFrame(self, monitor) && hasProtectedContentOnMonitor(monitor)) {
            if (renderCleanMonitorFB(monitor))
                g_state.cleanReadyMonitor = monitor;
        }

        callOriginalOnOutputCommit(self, monitor);
    }

    void hkFrameRenderMonitor(Screenshare::CScreenshareFrame* self) {
        const auto texture = resolveCleanTexture(self);
        if (!texture) {
            callOriginalFrameRenderMonitor(self);
            return;
        }

        const auto monitor   = self->m_session->monitor();
        const bool isCMAware = PROTO::colorManagement && PROTO::colorManagement->isClientCMAware(self->m_session->m_client);

        g_pHyprRenderer->m_renderData.transformDamage = false;
        g_pHyprRenderer->m_renderData.noSimplify      = true;

        CBox monBox = CBox{{}, monitor->m_pixelSize}
                          .transform(Math::wlTransformToHyprutils(Math::invertTransform(monitor->m_transform)), monitor->m_pixelSize.x,
                                     monitor->m_pixelSize.y)
                          .translate(-self->m_session->m_captureBox.pos());

        const bool oldRenderModifEnabled                  = g_pHyprRenderer->m_renderData.renderModif.enabled;
        g_pHyprRenderer->m_renderData.renderModif.enabled = false;

        g_pHyprRenderer->startRenderPass();
        g_pHyprRenderer->draw(
            CTexPassElement::SRenderData{
                .tex          = texture,
                .box          = monBox,
                .flipEndFrame = true,
                .cmBackToSRGB = !isCMAware,
            },
            {0, 0, monitor->m_pixelSize.x, monitor->m_pixelSize.y});

        g_pHyprRenderer->m_renderData.renderModif.enabled = oldRenderModifEnabled;

        if (self->m_overlayCursor) {
            CRegion  fakeDamage = {0, 0, INT16_MAX, INT16_MAX};
            Vector2D cursorPos  = g_pInputManager->getMouseCoordsInternal() - monitor->m_position - self->m_session->m_captureBox.pos() / monitor->m_scale;
            g_pPointerManager->renderSoftwareCursorsFor(monitor, Time::steadyNow(), fakeDamage, cursorPos, true);
        }
    }

    // ── Symbol Lookup & Lifecycle ────────────────────────────────────────────

    void* findSymbol(const std::string& name, std::string_view demangledMustContain) {
        const auto matches = HyprlandAPI::findFunctionsByName(g_state.handle, name);
        for (const auto& match : matches) {
            if (match.demangled.find(demangledMustContain) != std::string::npos)
                return match.address;
        }
        return nullptr;
    }

    void cleanupHooks() {
        auto removeHook = [](CFunctionHook*& hook) {
            if (hook) {
                HyprlandAPI::removeFunctionHook(g_state.handle, hook);
                hook = nullptr;
            }
        };
        removeHook(g_state.onOutputCommitHook);
        removeHook(g_state.frameRenderMonitorHook);
    }

    void installHookOrThrow(CFunctionHook* hook, std::string_view label) {
        if (hook && hook->hook())
            return;

        cleanupHooks();
        HyprlandAPI::addNotification(
            g_state.handle,
            std::format("[{}] Failed to hook {} (another screenshare plugin may already hook it)", PLUGIN_NAME, label),
            CHyprColor{1.0, 0.2, 0.2, 1.0}, 6000);
        throw std::runtime_error(std::format("[{}] Failed to install hook for {}", PLUGIN_NAME, label));
    }

    void evictMonitorFramebuffer(const PHLMONITOR& mon) {
        if (!mon)
            return;
        if (Render::GL::g_pHyprOpenGL)
            Render::GL::g_pHyprOpenGL->makeEGLCurrent();
        g_state.cleanFBs.erase(mon->m_id);
        if (g_state.cleanReadyMonitor == mon)
            g_state.cleanReadyMonitor.reset();
    }

    void cleanupFramebuffers() {
        if (Render::GL::g_pHyprOpenGL)
            Render::GL::g_pHyprOpenGL->makeEGLCurrent();
        g_state.cleanFBs.clear();
        g_state.cleanReadyMonitor.reset();
    }

} // namespace

// ── Hyprland Plugin Entrypoints ──────────────────────────────────────────────

APICALL EXPORT std::string PLUGIN_API_VERSION() {
    return HYPRLAND_API_VERSION;
}

APICALL EXPORT PLUGIN_DESCRIPTION_INFO PLUGIN_INIT(HANDLE handle) {
    g_state.handle = handle;

    const std::string runningHash = __hyprland_api_get_hash();
    const std::string clientHash  = __hyprland_api_get_client_hash();
    if (runningHash != clientHash) {
        HyprlandAPI::addNotification(
            g_state.handle,
            std::format("[{}] Version mismatch: rebuild plugin against the running Hyprland headers", PLUGIN_NAME),
            CHyprColor{1.0, 0.2, 0.2, 1.0}, 5000);
        throw std::runtime_error(std::format("[{}] Hyprland ABI hash mismatch", PLUGIN_NAME));
    }

    g_state.enabledConfig = makeShared<Config::Values::CBoolValue>(
        "plugin:invisishare:enabled", "Hide no_screen_share windows/layers completely instead of drawing a black privacy box", true);
    HyprlandAPI::addConfigValueV2(g_state.handle, g_state.enabledConfig);

    void* pOnOutputCommit     = findSymbol("onOutputCommit", "CScreenshareManager::onOutputCommit(");
    void* pFrameRenderMonitor = findSymbol("renderMonitor", "CScreenshareFrame::renderMonitor()");

    if (!pOnOutputCommit || !pFrameRenderMonitor) {
        throw std::runtime_error(std::format("[{}] Failed to resolve required Hyprland symbols (commit={}, frameMon={})",
                                             PLUGIN_NAME, pOnOutputCommit != nullptr, pFrameRenderMonitor != nullptr));
    }

    g_state.onOutputCommitHook     = HyprlandAPI::createFunctionHook(g_state.handle, pOnOutputCommit, reinterpret_cast<void*>(&hkOnOutputCommit));
    g_state.frameRenderMonitorHook = HyprlandAPI::createFunctionHook(g_state.handle, pFrameRenderMonitor, reinterpret_cast<void*>(&hkFrameRenderMonitor));

    installHookOrThrow(g_state.onOutputCommitHook, "CScreenshareManager::onOutputCommit");
    installHookOrThrow(g_state.frameRenderMonitorHook, "CScreenshareFrame::renderMonitor");

    g_state.monitorRemovedListener = Event::bus()->m_events.monitor.removed.listen([](PHLMONITOR mon) {
        evictMonitorFramebuffer(mon);
    });

    HyprlandAPI::addNotification(
        g_state.handle,
        std::format("[{}] Loaded: no_screen_share now hides windows cleanly", PLUGIN_NAME),
        CHyprColor{0.2, 0.9, 0.4, 1.0}, 3000);

    return {PLUGIN_NAME, PLUGIN_DESC, PLUGIN_AUTHOR, PLUGIN_VERSION};
}

APICALL EXPORT void PLUGIN_EXIT() {
    g_state.monitorRemovedListener.reset();
    cleanupHooks();
    cleanupFramebuffers();
    g_state.enabledConfig.reset();
}

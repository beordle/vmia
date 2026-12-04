#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <QEvent>
#include <QGenericPlugin>
#include <QGuiApplication>
#include <QPointer>
#include <QQuickWindow>
#include <QTimer>
#include <qpa/qplatformwindow.h>
#include <qpa/qwindowsysteminterface_p.h>
#include <utility>

#include "gpu-lifecycle.h"

class Recovery : public QObject {
public:
    Recovery() { QTimer::singleShot(0, this, &Recovery::connectToCompositor); }
    ~Recovery() override {
        if (lifecycle) vmia_gpu_lifecycle_v1_destroy(lifecycle);
        if (registry) wl_registry_destroy(registry);
    }

private:
    struct Window {
        QPointer<QQuickWindow> window;
        bool exposed;
        bool persistentSceneGraph;
        bool persistentGraphics;
    };

    static void setRenderExposure(QQuickWindow *window, bool exposed) {
        // Keep the native Wayland window mapped while changing Qt's render
        // exposure. QPA's public helper derives this flag from the window.
        const QRegion region = exposed ? QRegion(QRect(QPoint(), window->size())) : QRegion();
        QWindowSystemInterfacePrivate::ExposeEvent event(window, region);
        event.isExposed = exposed;
        QWindowSystemEventHandler dispatch;
        dispatch.sendEvent(&event);
    }

    bool eventFilter(QObject *object, QEvent *event) override {
        if (event->type() == QEvent::UpdateRequest) return true;
        if (event->type() == QEvent::Expose) {
            auto *window = static_cast<QQuickWindow *>(object);
            if (window->isExposed()) {
                setRenderExposure(window, false);
                return true;
            }
        }
        return false;
    }

    void connectToCompositor() {
        auto *wayland = qGuiApp->nativeInterface<QNativeInterface::QWaylandApplication>();
        if (!wayland) return;
        display = wayland->display();
        registry = wl_display_get_registry(display);
        static const wl_registry_listener listener = {
            [](void *data, wl_registry *registry, uint32_t name, const char *interface, uint32_t) {
                auto *client = static_cast<Recovery *>(data);
                if (client->lifecycle || qstrcmp(interface, vmia_gpu_lifecycle_v1_interface.name)) return;
                client->lifecycle = static_cast<vmia_gpu_lifecycle_v1 *>(
                    wl_registry_bind(registry, name, &vmia_gpu_lifecycle_v1_interface, 1));
                static const vmia_gpu_lifecycle_v1_listener lifecycleListener = {
                    [](void *data, vmia_gpu_lifecycle_v1 *, uint32_t ticket) {
                        auto *client = static_cast<Recovery *>(data);
                        QTimer::singleShot(0, client, [client, ticket] { client->prepare(ticket); });
                    },
                    [](void *data, vmia_gpu_lifecycle_v1 *, uint32_t high, uint32_t low) {
                        auto *client = static_cast<Recovery *>(data);
                        const quint64 generation = (quint64(high) << 32) | low;
                        QTimer::singleShot(0, client, [client, generation] { client->resume(generation); });
                    },
                };
                vmia_gpu_lifecycle_v1_add_listener(client->lifecycle, &lifecycleListener, client);
                wl_display_flush(client->display);
                if (qEnvironmentVariableIsSet("VMIA_GPU_RECOVERY_TRACE")) qInfo("vmia Qt GPU recovery registered");
            },
            [](void *, wl_registry *, uint32_t) {},
        };
        wl_registry_add_listener(registry, &listener, this);
        wl_display_flush(display);
    }

    void restoreExposure() {
        const auto windows = std::exchange(paused, {});
        for (const Window &info : windows) {
            auto *window = info.window.data();
            if (!window) continue;
            window->removeEventFilter(this);
            window->setPersistentSceneGraph(info.persistentSceneGraph);
            window->setPersistentGraphics(info.persistentGraphics);
            if (info.exposed && window->isVisible() && window->handle()) {
                setRenderExposure(window, true);
                if (info.window) info.window->update();
            }
        }
    }

    void prepare(uint32_t ticket) {
        ++resumeRequest;
        if (prepared) {
            vmia_gpu_lifecycle_v1_prepared(lifecycle, ticket, true);
            wl_display_flush(display);
            return;
        }
        bool success = true;
        const auto windows = QGuiApplication::allWindows();
        for (auto *candidate : windows) {
            auto *window = qobject_cast<QQuickWindow *>(candidate);
            if (window && window->handle()) {
                paused.append({window, window->isExposed(), window->isPersistentSceneGraph(),
                               window->isPersistentGraphics()});
                window->installEventFilter(this);
            }
        }
        if (!paused.isEmpty()) {
            for (const Window &info : std::as_const(paused)) {
                auto *window = info.window.data();
                if (!window) continue;
                window->setPersistentSceneGraph(false);
                window->setPersistentGraphics(false);
                setRenderExposure(window, false);
                if (info.window) info.window->releaseResources();
                if (info.window && info.window->isSceneGraphInitialized()) {
                    qWarning("VMIA Qt scene graph did not release its graphics resources");
                    success = false;
                }
            }
            if (success && QQuickWindow::graphicsApi() == QSGRendererInterface::OpenGL) {
                eglDisplay = eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, display, nullptr);
                for (const Window &info : std::as_const(paused)) {
                    if (info.window && info.window->handle()) info.window->handle()->invalidateSurface();
                }
                success = eglDisplay != EGL_NO_DISPLAY && eglTerminate(eglDisplay);
                if (!success) {
                    qWarning("VMIA could not release the old EGL device (0x%x)", eglGetError());
                    eglDisplay = EGL_NO_DISPLAY;
                }
            }
        }
        if (!success) restoreExposure();
        prepared = success;
        vmia_gpu_lifecycle_v1_prepared(lifecycle, ticket, success);
        wl_display_flush(display);
        if (success && qEnvironmentVariableIsSet("VMIA_GPU_RECOVERY_TRACE")) qInfo("vmia Qt GPU paused");
    }

    void resume(quint64 generation) {
        if (prepared) resume(generation, ++resumeRequest);
    }

    void resume(quint64 generation, quint64 request) {
        if (!prepared || request != resumeRequest) return;
        if (eglDisplay != EGL_NO_DISPLAY) {
            if (!eglInitialize(eglDisplay, nullptr, nullptr)) {
                QTimer::singleShot(100, this, [this, generation, request] { resume(generation, request); });
                return;
            }
            eglDisplay = EGL_NO_DISPLAY;
        }
        prepared = false;
        restoreExposure();
        if (qEnvironmentVariableIsSet("VMIA_GPU_RECOVERY_TRACE"))
            qInfo("vmia Qt GPU resumed %llu", static_cast<unsigned long long>(generation));
    }

    wl_display *display = nullptr;
    wl_registry *registry = nullptr;
    vmia_gpu_lifecycle_v1 *lifecycle = nullptr;
    QList<Window> paused;
    EGLDisplay eglDisplay = EGL_NO_DISPLAY;
    quint64 resumeRequest = 0;
    bool prepared = false;
};

class RecoveryPlugin : public QGenericPlugin {
    Q_OBJECT
    Q_PLUGIN_METADATA(IID QGenericPluginFactoryInterface_iid FILE "recovery.json")
public:
    QObject *create(const QString &key, const QString &) override {
        return key == QStringLiteral("vmia-gpu-recovery") ? new Recovery : nullptr;
    }
};

#include "recovery.moc"

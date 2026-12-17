#pragma once

#include "ui_view.h"

#include <EGL/egl.h>
#include <functional>
#include <memory>

struct ANativeWindow;
class UiRenderer;
namespace Rml
{
class Context;
}

class UiScreen
{
public:
    using MakeView = std::function<std::unique_ptr<UiView>(Rml::Context & context)>;

    explicit UiScreen(MakeView makeView);
    ~UiScreen();

    bool Create();
    void SetWindow(ANativeWindow * window, int width, int height);
    void SetMetrics(float density, int insetLeft, int insetTop, int insetRight, int insetBottom);
    void Touch(int action, float x, float y);
    void Event(const std::string & name, const std::string & payload);

    bool HasSurface() const { return m_surface != EGL_NO_SURFACE; }
    EGLSurface Surface() const { return m_surface; }
    bool Animating() const;
    void Render(UiRenderer & renderer);

    enum TouchAction
    {
        TouchDown = 0,
        TouchMove = 1,
        TouchUp = 2,
        TouchCancel = 3,
    };

private:
    UiScreen(const UiScreen &) = delete;
    UiScreen & operator=(const UiScreen &) = delete;

    // Kept as it can own what the view refers to.
    const MakeView m_makeView;
    Rml::Context * m_context = nullptr;
    std::unique_ptr<UiView> m_view;
    ANativeWindow * m_window = nullptr;
    EGLSurface m_surface = EGL_NO_SURFACE;
    int m_width = 0;
    int m_height = 0;
    bool m_touching = false;
};

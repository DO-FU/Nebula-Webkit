#pragma once

#include "NebulaTrace.h"
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <d3d11_1.h>
#include <wrl/client.h>
#include <WebCore/TextureMapperFlags.h>

// Construct, draw and release only on the WCScene compositor context.
// Each transfer owns a separate NT handle. No handle numbers cross IPC as data.
namespace WebKit {
class NebulaAngle final : public WebCore::TextureMapperPlatformLayer {
    WTF_MAKE_TZONE_ALLOCATED_INLINE(NebulaAngle);
    EGLDisplay display { EGL_NO_DISPLAY };
    EGLSurface surface { EGL_NO_SURFACE };
    GLuint texture { 0 };
    Microsoft::WRL::ComPtr<IDXGIKeyedMutex> mutex;
    bool acquired { false };
    bool bound { false };
    bool painted { false };
public:
    bool importFrame(HANDLE handle)
    {
        display = eglGetCurrentDisplay();
        if (!display || !handle)
            return false;
        auto queryDisplay = reinterpret_cast<PFNEGLQUERYDISPLAYATTRIBEXTPROC>(eglGetProcAddress("eglQueryDisplayAttribEXT"));
        auto queryDevice = reinterpret_cast<PFNEGLQUERYDEVICEATTRIBEXTPROC>(eglGetProcAddress("eglQueryDeviceAttribEXT"));
        EGLAttrib adapter = 0, native = 0;
        if (!queryDisplay || !queryDevice || !queryDisplay(display, EGL_DEVICE_EXT, &adapter)
            || !queryDevice(reinterpret_cast<EGLDeviceEXT>(adapter), EGL_D3D11_DEVICE_ANGLE, &native) || !native)
            return false;
        Microsoft::WRL::ComPtr<ID3D11Device1> device;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> frame;
        if (FAILED(reinterpret_cast<ID3D11Device*>(native)->QueryInterface(IID_PPV_ARGS(&device)))
            || FAILED(device->OpenSharedResource1(handle, IID_PPV_ARGS(&frame))) || FAILED(frame.As(&mutex)))
            return false;
        D3D11_TEXTURE2D_DESC desc { };
        frame->GetDesc(&desc);
        if (desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM || desc.ArraySize != 1 || desc.MipLevels != 1
            || desc.SampleDesc.Count != 1 || !desc.Width || !desc.Height || desc.Width > 8192 || desc.Height > 8192)
            return false;
        // Never block the compositor on a missing producer. Retain the previous frame.
        if (mutex->AcquireSync(1, 0) != S_OK)
            return false;
        acquired = true;
        const EGLint attributes[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
            EGL_BIND_TO_TEXTURE_RGBA, EGL_TRUE, EGL_ALPHA_SIZE, 8, EGL_NONE };
        EGLConfig config { };
        EGLint count = 0;
        if (!eglChooseConfig(display, attributes, &config, 1, &count) || !count)
            return false;
        const EGLint binding[] = { EGL_TEXTURE_FORMAT, EGL_TEXTURE_RGBA, EGL_TEXTURE_TARGET, EGL_TEXTURE_2D, EGL_NONE };
        surface = eglCreatePbufferFromClientBuffer(display, EGL_D3D_TEXTURE_ANGLE, frame.Get(), config, binding);
        if (!surface)
            return false;
        GLint previous = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous);
        glGenTextures(1, &texture);
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        bound = eglBindTexImage(display, surface, EGL_BACK_BUFFER);
        glBindTexture(GL_TEXTURE_2D, previous);
        return bound;
    }
    ~NebulaAngle() final
    {
        if (bound)
            eglReleaseTexImage(display, surface, EGL_BACK_BUFFER);
        if (texture)
            glDeleteTextures(1, &texture);
        if (surface)
            eglDestroySurface(display, surface);
        if (acquired)
            mutex->ReleaseSync(1);
    }
    void paintToTextureMapper(WebCore::TextureMapper& mapper, const WebCore::FloatRect& rect,
        const WebCore::TransformationMatrix& transform, float opacity) final
    {
        mapper.drawTexture(texture, { }, rect, transform, opacity);
        if (!painted) {
            painted = true;
            static std::atomic<unsigned> draws { 0 };
            Nebula::traceFrame("ANGLE draw\n", draws);
        }
    }
};
}

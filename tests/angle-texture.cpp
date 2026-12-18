// Standalone interoperability check. Run against the same ANGLE DLLs as Nebula.
// A synthetic BGRA surface matches VideoTarget. No CPU readback or browser IPC.
#include <d3d11.h>
#include <wrl/client.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <cstdio>

#define REQUIRE(x) do { if (!(x)) { std::fprintf(stderr, "%s failed, EGL %x\n", #x, eglGetError()); return 1; } } while (0)

int main()
{
    auto display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    REQUIRE(display && eglInitialize(display, nullptr, nullptr));
    auto queryDisplay = reinterpret_cast<PFNEGLQUERYDISPLAYATTRIBEXTPROC>(eglGetProcAddress("eglQueryDisplayAttribEXT"));
    auto queryDevice = reinterpret_cast<PFNEGLQUERYDEVICEATTRIBEXTPROC>(eglGetProcAddress("eglQueryDeviceAttribEXT"));
    EGLAttrib handle = 0, device = 0;
    REQUIRE(queryDisplay && queryDevice && queryDisplay(display, EGL_DEVICE_EXT, &handle));
    REQUIRE(queryDevice(reinterpret_cast<EGLDeviceEXT>(handle), EGL_D3D11_DEVICE_ANGLE, &device) && device);
    auto d3d = reinterpret_cast<ID3D11Device*>(device);
    const EGLint attributes[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_BIND_TO_TEXTURE_RGBA, EGL_TRUE, EGL_ALPHA_SIZE, 8, EGL_NONE };
    EGLConfig config{};
    EGLint count{};
    REQUIRE(eglChooseConfig(display, attributes, &config, 1, &count) && count);
    const EGLint version[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    auto context = eglCreateContext(display, config, EGL_NO_CONTEXT, version);
    const EGLint size[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
    auto dummy = eglCreatePbufferSurface(display, config, size);
    REQUIRE(context && dummy && eglMakeCurrent(display, dummy, dummy, context));

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = 1920;
    desc.Height = 1080;
    desc.ArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> frame;
    REQUIRE(SUCCEEDED(d3d->CreateTexture2D(&desc, nullptr, &frame)));
    const EGLint binding[] = { EGL_TEXTURE_FORMAT, EGL_TEXTURE_RGBA, EGL_TEXTURE_TARGET, EGL_TEXTURE_2D, EGL_NONE };
    auto surface = eglCreatePbufferFromClientBuffer(display, EGL_D3D_TEXTURE_ANGLE, frame.Get(), config, binding);
    REQUIRE(surface);
    GLuint texture{};
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    REQUIRE(eglBindTexImage(display, surface, EGL_BACK_BUFFER));
    REQUIRE(glGetError() == GL_NO_ERROR);
    REQUIRE(eglReleaseTexImage(display, surface, EGL_BACK_BUFFER));
    glDeleteTextures(1, &texture);
    eglDestroySurface(display, surface);
    frame.Reset();
    eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroySurface(display, dummy);
    eglDestroyContext(display, context);
    eglTerminate(display);
    std::puts("PASS D3D11 BGRA 1920x1080 -> ANGLE GLES2 texture");
}

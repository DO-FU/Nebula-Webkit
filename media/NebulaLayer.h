#pragma once
#include <WebCore/TextureMapperPlatformLayer.h>
#include <wtf/win/Win32Handle.h>
#include <optional>

namespace WebCore {
class NebulaLayer final : public TextureMapperPlatformLayer {
public:
    ~NebulaLayer() final
    {
        if (client())
            client()->platformLayerWillBeDestroyed();
    }
    void update(void* shared)
    {
        m_shared = shared;
        if (client())
            client()->setPlatformLayerNeedsDisplay();
    }
    std::optional<Win32Handle> handle() const
    {
        HANDLE copy = nullptr;
        if (!m_shared || !DuplicateHandle(GetCurrentProcess(), m_shared, GetCurrentProcess(), &copy, 0, FALSE, DUPLICATE_SAME_ACCESS))
            return std::nullopt;
        return Win32Handle::adopt(copy);
    }
    void paintToTextureMapper(TextureMapper&, const FloatRect&, const TransformationMatrix&, float) final { }
private:
    void* m_shared { nullptr };
};
}

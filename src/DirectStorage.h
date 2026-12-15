#pragma once

class GraphicRHI;

// Owns the DirectStorage factory, queues, status arrays and completion fence ring.
class DirectStorage
{
public:
    DirectStorage();
    ~DirectStorage();

    DirectStorage(const DirectStorage&) = delete;
    DirectStorage& operator=(const DirectStorage&) = delete;

    // Returns false on any failure; the caller should continue with DirectStorage disabled.
    bool Initialize(GraphicRHI& rhi, uint32_t stagingMiB, uint32_t queueCapacity);
    void Shutdown();
    bool IsAvailable() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_Impl;
};

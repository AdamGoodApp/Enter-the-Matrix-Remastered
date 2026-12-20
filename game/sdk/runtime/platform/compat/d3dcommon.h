#pragma once
// Apple: ID3DBlob, the byte buffer compiled shaders travel in (glslang's SPIR-V words on Apple)
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>

#include "windows.h"

struct alignas(16) ID3DBlob {
    void* GetBufferPointer() { return data_; }
    size_t GetBufferSize() const { return size_; }
    uint32_t AddRef() { return ++refs_; }
    uint32_t Release() {
        uint32_t left = --refs_;
        if (!left) {
            this->~ID3DBlob();
            ::operator delete(this);
        }
        return left;
    }

    // a blob of size bytes, one reference
    static ID3DBlob* Make(size_t size) {
        void* mem = ::operator new(sizeof(ID3DBlob) + size, std::nothrow);
        if (!mem) return nullptr;
        auto* b = new (mem) ID3DBlob;
        b->data_ = reinterpret_cast<uint8_t*>(b) + sizeof(ID3DBlob);
        b->size_ = size;
        return b;
    }

private:
    ID3DBlob() = default;
    ~ID3DBlob() = default;
    std::atomic<uint32_t> refs_{1};
    void* data_ = nullptr;
    size_t size_ = 0;
};
static_assert(sizeof(ID3DBlob) % 16 == 0, "the blob's bytes follow it 16-byte aligned");

inline HRESULT D3DCreateBlob(size_t size, ID3DBlob** blob) {
    *blob = ID3DBlob::Make(size);
    return *blob ? S_OK : E_OUTOFMEMORY;
}

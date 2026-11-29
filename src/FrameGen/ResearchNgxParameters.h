#pragma once

#include <d3d12.h>
#include <nvsdk_ngx_params.h>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <variant>

namespace TheosRenderPipeline
{
    // Research stand-in for NGX core's parameter map. Like the core's, Get
    // converts between numeric types and between pointer types.
    class ResearchParameters final : public NVSDK_NGX_Parameter
    {
    public:
        void Set(const char* a_name, unsigned long long a_value) override { Put(a_name, a_value); }
        void Set(const char* a_name, float a_value) override { Put(a_name, a_value); }
        void Set(const char* a_name, double a_value) override { Put(a_name, a_value); }
        void Set(const char* a_name, unsigned int a_value) override { Put(a_name, a_value); }
        void Set(const char* a_name, int a_value) override { Put(a_name, a_value); }
        void Set(const char* a_name, ID3D11Resource* a_value) override { Put(a_name, static_cast<void*>(a_value)); }
        void Set(const char* a_name, ID3D12Resource* a_value) override { Put(a_name, static_cast<void*>(a_value)); }
        void Set(const char* a_name, void* a_value) override { Put(a_name, a_value); }
        NVSDK_NGX_Result Get(const char* a_name, unsigned long long* a_value) const override { return Number(a_name, a_value); }
        NVSDK_NGX_Result Get(const char* a_name, float* a_value) const override { return Number(a_name, a_value); }
        NVSDK_NGX_Result Get(const char* a_name, double* a_value) const override { return Number(a_name, a_value); }
        NVSDK_NGX_Result Get(const char* a_name, unsigned int* a_value) const override { return Number(a_name, a_value); }
        NVSDK_NGX_Result Get(const char* a_name, int* a_value) const override { return Number(a_name, a_value); }
        NVSDK_NGX_Result Get(const char* a_name, ID3D11Resource** a_value) const override { return Pointer(a_name, a_value); }
        NVSDK_NGX_Result Get(const char* a_name, ID3D12Resource** a_value) const override { return Pointer(a_name, a_value); }
        NVSDK_NGX_Result Get(const char* a_name, void** a_value) const override { return Pointer(a_name, a_value); }
        void Reset() override { values_.clear(); }
        std::size_t Count() const { return values_.size(); }

    private:
        using Value = std::variant<unsigned long long, float, double, unsigned int, int, void*>;

        template <class T>
        void Put(const char* a_name, T a_value)
        {
            if (a_name) { values_[a_name] = a_value; }
        }

        template <class T>
        NVSDK_NGX_Result Number(const char* a_name, T* a_value) const
        {
            const auto it = a_name ? values_.find(a_name) : values_.end();
            if (it == values_.end() || !a_value || std::holds_alternative<void*>(it->second)) { return NVSDK_NGX_Result_Fail; }
            std::visit([&](auto stored) {
                if constexpr (!std::is_pointer_v<decltype(stored)>) { *a_value = static_cast<T>(stored); }
            }, it->second);
            return NVSDK_NGX_Result_Success;
        }

        template <class T>
        NVSDK_NGX_Result Pointer(const char* a_name, T** a_value) const
        {
            const auto it = a_name ? values_.find(a_name) : values_.end();
            if (it == values_.end() || !a_value || !std::holds_alternative<void*>(it->second)) { return NVSDK_NGX_Result_Fail; }
            *a_value = static_cast<T*>(std::get<void*>(it->second));
            return NVSDK_NGX_Result_Success;
        }

        std::unordered_map<std::string, Value> values_;
    };
}

#pragma once
#include <d3d11.h>
#include <d3d10.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <vector>

// The producer owns the D3D device. DirectShow clients keep the existing RGB24 ABI.
class GpuVideo {
    template<class T> using Ptr = Microsoft::WRL::ComPtr<T>;
    Ptr<ID3D11Device> device;
    Ptr<ID3D11DeviceContext> context;
    Ptr<IMFDXGIDeviceManager> manager;
    Ptr<ID3D11ComputeShader> shader;
    Ptr<ID3D11Texture2D> planes;
    Ptr<ID3D11ShaderResourceView> y, uv;
    Ptr<ID3D11Buffer> packed, staging, params;
    Ptr<ID3D11UnorderedAccessView> target;
    UINT texW = 0, texH = 0, capacity = 0;

    // Four RGB24 pixels occupy three aligned words. Use the same limited-range
    // BT.709 integer coefficients as the software path, including rounding.
    static constexpr char source[] = R"shader(
Texture2D<float> Y : register(t0);
Texture2D<float2> UV : register(t1);
RWBuffer<uint> outputRGB : register(u0);
cbuffer Params { uint width, height, left, top, turn, count, pad1, pad2; }
uint pixel(uint i) {
    if (i >= count) return 0;
    uint stride = (turn & 1) ? height : width;
    uint x = i % stride, y = i / stride;
    uint2 p = uint2(x,y);
    if (turn == 1) p = uint2(y,height-1-x);
    if (turn == 2) p = uint2(width-1-x,height-1-y);
    if (turn == 3) p = uint2(width-1-y,x);
    p += uint2(left,top);
    int l = (int(round(Y.Load(int3(p,0))*255))-16)*298;
    int2 c = int2(round(UV.Load(int3(p/2,0))*255))-128;
    int3 rgb = (l + int3(459*c.y,-55*c.x-136*c.y,541*c.x) + 128) >> 8;
    uint3 v = uint3(clamp(rgb,0,255));
    return v.r | (v.g<<8) | (v.b<<16);
}
[numthreads(128,1,1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint i=id.x*4;
    if(i>=count) return;
    uint a=pixel(i), b=pixel(i+1), c=pixel(i+2), d=pixel(i+3);
    outputRGB[id.x*3]=a|(b<<24);
    outputRGB[id.x*3+1]=(b>>8)|(c<<16);
    outputRGB[id.x*3+2]=(c>>16)|(d<<8);
}
)shader";

    bool prepare(UINT w, UINT h, UINT bytes) {
        if (w == texW && h == texH && capacity == bytes) return true;
        capacity = 0;
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = w; desc.Height = h;
        desc.ArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
        desc.Format = DXGI_FORMAT_NV12;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(device->CreateTexture2D(&desc, nullptr, &planes))) return false;
        D3D11_SHADER_RESOURCE_VIEW_DESC view{};
        view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        view.Texture2D.MipLevels = 1;
        view.Format = DXGI_FORMAT_R8_UNORM;
        if (FAILED(device->CreateShaderResourceView(planes.Get(), &view, &y))) return false;
        view.Format = DXGI_FORMAT_R8G8_UNORM;
        if (FAILED(device->CreateShaderResourceView(planes.Get(), &view, &uv))) return false;
        D3D11_BUFFER_DESC b{};
        b.ByteWidth = bytes;
        b.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        if (FAILED(device->CreateBuffer(&b, nullptr, &packed))) return false;
        D3D11_UNORDERED_ACCESS_VIEW_DESC u{};
        u.Format = DXGI_FORMAT_R32_UINT;
        u.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        u.Buffer.NumElements = bytes / 4;
        if (FAILED(device->CreateUnorderedAccessView(packed.Get(), &u, &target))) return false;
        b.BindFlags = 0;
        b.Usage = D3D11_USAGE_STAGING;
        b.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(device->CreateBuffer(&b, nullptr, &staging))) return false;
        texW = w; texH = h; capacity = bytes;
        return true;
    }

public:
    bool attach(IMFTransform *mft) {
        UINT flags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
            nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context))) return false;
        Ptr<ID3D10Multithread> lock;
        if (FAILED(context.As(&lock))) return false;
        lock->SetMultithreadProtected(TRUE);
        UINT token = 0;
        if (FAILED(MFCreateDXGIDeviceManager(&token, &manager)) ||
            FAILED(manager->ResetDevice(device.Get(), token))) return false;
        Ptr<ID3DBlob> code, error;
        if (FAILED(D3DCompile(source, sizeof(source)-1, nullptr, nullptr, nullptr, "main",
            "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &error))) {
            if (error) OutputDebugStringA((char*)error->GetBufferPointer());
            return false;
        }
        D3D11_BUFFER_DESC b{};
        b.ByteWidth = 32;
        b.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        if (FAILED(device->CreateBuffer(&b, nullptr, &params)) ||
            FAILED(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader))) return false;
        return SUCCEEDED(mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)manager.Get()));
    }

    bool convert(IMFSample *sample, UINT w, UINT h, UINT x, UINT row, UINT turn, std::vector<uint8_t> &rgb) {
        Ptr<IMFMediaBuffer> buffer;
        Ptr<IMFDXGIBuffer> dx;
        Ptr<ID3D11Texture2D> texture;
        UINT index = 0;
        if (FAILED(sample->GetBufferByIndex(0, &buffer)) || FAILED(buffer.As(&dx)) ||
            FAILED(dx->GetResource(IID_PPV_ARGS(&texture))) || FAILED(dx->GetSubresourceIndex(&index))) return false;
        D3D11_TEXTURE2D_DESC d{};
        texture->GetDesc(&d);
        UINT pixels = w*h;
        if (d.Format != DXGI_FORMAT_NV12 || x+w > d.Width || row+h > d.Height ||
            pixels > 65535u*512 || !prepare(d.Width, d.Height, ((pixels+3)/4)*12)) return false;
        context->CopySubresourceRegion(planes.Get(), 0, 0, 0, 0, texture.Get(), index, nullptr);
        UINT values[8] = {w,h,x,row,turn,pixels};
        context->UpdateSubresource(params.Get(), 0, nullptr, values, 0, 0);
        context->CSSetShader(shader.Get(), nullptr, 0);
        context->CSSetConstantBuffers(0, 1, params.GetAddressOf());
        ID3D11ShaderResourceView *views[] = {y.Get(), uv.Get()};
        context->CSSetShaderResources(0, 2, views);
        context->CSSetUnorderedAccessViews(0, 1, target.GetAddressOf(), nullptr);
        context->Dispatch((pixels+511)/512, 1, 1);
        ID3D11UnorderedAccessView *none = nullptr;
        context->CSSetUnorderedAccessViews(0, 1, &none, nullptr);
        ID3D11ShaderResourceView *empty[2] = {};
        context->CSSetShaderResources(0, 2, empty);
        context->CopyResource(staging.Get(), packed.Get());
        rgb.resize((size_t)pixels*3);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
        memcpy(rgb.data(), mapped.pData, rgb.size());
        context->Unmap(staging.Get(), 0);
        return true;
    }
};

#pragma once
#include <d3d12.h>
#include "adaptive_shared.h"
#include "adaptive_shader.h"
inline HRESULT BuildAdaptive(ID3D12Device* device, PFN_D3D12_SERIALIZE_ROOT_SIGNATURE serialize,
                             ID3D12RootSignature** root,ID3D12PipelineState** pso)
{
    if(!serialize)return E_NOINTERFACE;
    const D3D12_DESCRIPTOR_RANGE ranges[]={
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV,AD_SRVS,0,0,0},
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV,3,0,0,AD_SRVS}};
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable={2,ranges};
    D3D12_ROOT_SIGNATURE_DESC spec{2,params,0,nullptr,D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ID3DBlob *binary{},*error{};
    auto hr=serialize(&spec,D3D_ROOT_SIGNATURE_VERSION_1,&binary,&error);
    if(error)error->Release();
    if(FAILED(hr))return hr;
    hr=device->CreateRootSignature(0,binary->GetBufferPointer(),binary->GetBufferSize(),IID_PPV_ARGS(root));
    binary->Release();
    if(FAILED(hr))return hr;
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature=*root;
    desc.CS={adaptive_cso,sizeof adaptive_cso};
    return device->CreateComputePipelineState(&desc,IID_PPV_ARGS(pso));
}

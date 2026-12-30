/**************************************************************************/
/*  dlss_preparation_d3d12.cpp                                            */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#include "drivers/streamline/streamline_context.h"

#if defined(STREAMLINE_ENABLED) && defined(THREADS_ENABLED)
#include <windows.h>

#include <d3d12.h>
#include <wrl/client.h>

// Streamline Programming Guide 2.8, 2.9 and DLSS guide 4.0. Allocation uses
// all four SR tags. Present may already have recycled the real frame by the
// time the worker starts. Use private, initialized resources of the requested
// size, never the current frame's textures, list, fence or frame token.
bool StreamlineContext::allocate_sr_d3d12(void *p_device, sl::ViewportHandle p_view, Size2i p_in, Size2i p_out) {
	using Microsoft::WRL::ComPtr;
	ID3D12Device *device = static_cast<ID3D12Device *>(p_device);
	if (!device) {
		return false;
	}
	ComPtr<ID3D12CommandQueue> queue;
	ComPtr<ID3D12CommandAllocator> allocator;
	ComPtr<ID3D12GraphicsCommandList> list;
	ComPtr<ID3D12Fence> fence;
	D3D12_COMMAND_QUEUE_DESC queue_desc = {};
	queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	if (FAILED(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue))) ||
			FAILED(device->CreateCommandAllocator(queue_desc.Type, IID_PPV_ARGS(&allocator))) ||
			FAILED(device->CreateCommandList(0, queue_desc.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list))) ||
			FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
		return false;
	}

	constexpr sl::BufferType types[] = { sl::kBufferTypeScalingInputColor, sl::kBufferTypeScalingOutputColor, sl::kBufferTypeDepth, sl::kBufferTypeMotionVectors };
	constexpr DXGI_FORMAT formats[] = { DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R16G16_FLOAT };
	constexpr unsigned count = 4;
	ComPtr<ID3D12Resource> images[count];
	ComPtr<ID3D12DescriptorHeap> views;
	D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {};
	heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
	heap_desc.NumDescriptors = count;
	if (FAILED(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&views)))) {
		return false;
	}

	D3D12_HEAP_PROPERTIES heap = {};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	heap.CreationNodeMask = heap.VisibleNodeMask = 1;
	const UINT stride = device->GetDescriptorHandleIncrementSize(heap_desc.Type);
	D3D12_CPU_DESCRIPTOR_HANDLE rtv = views->GetCPUDescriptorHandleForHeapStart();
	D3D12_RESOURCE_BARRIER barriers[count] = {};
	sl::Resource resources[count];
	sl::ResourceTag tags[count];
	sl::ResourceTag clear[count];
	for (unsigned i = 0; i < count; i++) {
		const bool output = types[i] == sl::kBufferTypeScalingOutputColor;
		const Size2i size = output ? p_out : p_in;
		D3D12_RESOURCE_DESC desc = {};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		desc.Width = size.x;
		desc.Height = size.y;
		desc.DepthOrArraySize = desc.MipLevels = 1;
		desc.Format = formats[i];
		desc.SampleDesc.Count = 1;
		desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		if (output) {
			desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		}
		if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&images[i])))) {
			return false;
		}
		device->CreateRenderTargetView(images[i].Get(), nullptr, rtv);
		const float zero[4] = {};
		list->ClearRenderTargetView(rtv, zero, 0, nullptr);
		rtv.ptr += stride;
		barriers[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		barriers[i].Transition = { images[i].Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON };
		resources[i] = sl::Resource(sl::ResourceType::eTex2d, images[i].Get(), D3D12_RESOURCE_STATE_COMMON);
		resources[i].width = size.x;
		resources[i].height = size.y;
		resources[i].mipLevels = resources[i].arrayLayers = 1;
		resources[i].nativeFormat = desc.Format;
		tags[i] = sl::ResourceTag(&resources[i], types[i], sl::ResourceLifecycle::eValidUntilPresent);
		clear[i] = sl::ResourceTag(nullptr, types[i], sl::ResourceLifecycle::eValidUntilPresent);
	}
	list->ResourceBarrier(count, barriers);

	const bool allocated = slSetTag(p_view, tags, count, list.Get()) == sl::Result::eOk &&
			slAllocateResources(list.Get(), sl::kFeatureDLSS, p_view) == sl::Result::eOk;
	bool completed = false;
	if (SUCCEEDED(list->Close())) {
		ID3D12CommandList *lists[] = { list.Get() };
		queue->ExecuteCommandLists(1, lists);
		// A null event blocks this worker only. Drain even if allocation
		// failed after recording GPU work.
		if (SUCCEEDED(queue->Signal(fence.Get(), 1))) {
			if (FAILED(fence->SetEventOnCompletion(1, nullptr))) {
				while (fence->GetCompletedValue() == 0) {
					Sleep(1);
				}
			}
			completed = fence->GetCompletedValue() == 1;
		}
	}
	const bool released = slSetTag(p_view, clear, count, nullptr) == sl::Result::eOk;
	return allocated && completed && released;
}
#endif

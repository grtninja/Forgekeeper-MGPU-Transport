/*
 * Copyright (C) 2026
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <node_api.h>

#include <memory>
#include <new>
#include <string_view>
#include <utility>

#include "electron_texture_frame.hpp"

namespace renodx::addons::dlss5::mgpu_phase1 {

// The native output owner supplies its actual encoding. Texture storage alone
// cannot distinguish sRGB, linear HDR, PQ, or their primaries and range.
struct ElectronColorSpace {
  std::string_view primaries;
  std::string_view transfer;
  std::string_view matrix;
  std::string_view range;
};

// Optional Node-API boundary for the in-process Sandbox main addon. The caller
// must verify Electron's actual sharedTexture API before calling import with
// the returned object. No COM address is exposed to JS or another process.
//
// napi_ok with gpu_result != S_OK returns no request (S_FALSE means pending).
// On success, pass the WHOLE request to sharedTexture.importSharedTexture.
// Its native closure retains the frame until allReferencesReleased, including
// across sendSharedTexture promise completion. Do not manually invoke that
// callback while Electron still owns the texture. Unimported requests may be
// garbage-collected normally; the callback finalizer releases their owner.
[[nodiscard]] inline napi_status CreateElectronImportRequest(
    napi_env env, const std::shared_ptr<ElectronTextureFrame>& frame,
    const ElectronColorSpace& actual_color_space, napi_value* request, HRESULT* gpu_result) {
  if (request != nullptr) *request = nullptr;
  if (gpu_result != nullptr) *gpu_result = E_INVALIDARG;
  if (env == nullptr || !frame || request == nullptr || gpu_result == nullptr
      || actual_color_space.primaries.empty() || actual_color_space.transfer.empty()
      || actual_color_space.matrix.empty() || actual_color_space.range.empty()) return napi_invalid_arg;
  ElectronTextureInfo info;
  *gpu_result = frame->GetCompletedTexture(&info);
  if (*gpu_result != S_OK) return napi_ok;

  napi_value root = nullptr, texture_info = nullptr, handle = nullptr, coded_size = nullptr, color_space = nullptr;
  for (auto* object : {&root, &texture_info, &handle, &coded_size, &color_space}) {
    const auto status = napi_create_object(env, object);
    if (status != napi_ok) return status;
  }
  napi_value value = nullptr;
  auto status = napi_create_buffer_copy(env, info.nt_handle.size(), info.nt_handle.data(), nullptr, &value);
  if (status != napi_ok) return status;
  status = napi_set_named_property(env, handle, "ntHandle", value);
  if (status != napi_ok) return status;
  status = napi_set_named_property(env, texture_info, "handle", handle);
  if (status != napi_ok) return status;
  for (const auto& [name, dimension] : {std::pair{"width", info.width}, std::pair{"height", info.height}}) {
    status = napi_create_uint32(env, dimension, &value);
    if (status != napi_ok) return status;
    status = napi_set_named_property(env, coded_size, name, value);
    if (status != napi_ok) return status;
  }
  status = napi_set_named_property(env, texture_info, "codedSize", coded_size);
  if (status != napi_ok) return status;
  status = napi_create_string_utf8(env, info.pixel_format.data(), info.pixel_format.size(), &value);
  if (status != napi_ok) return status;
  status = napi_set_named_property(env, texture_info, "pixelFormat", value);
  if (status != napi_ok) return status;
  for (const auto& [name, field] : {std::pair{"primaries", actual_color_space.primaries},
                                    std::pair{"transfer", actual_color_space.transfer},
                                    std::pair{"matrix", actual_color_space.matrix},
                                    std::pair{"range", actual_color_space.range}}) {
    status = napi_create_string_utf8(env, field.data(), field.size(), &value);
    if (status != napi_ok) return status;
    status = napi_set_named_property(env, color_space, name, value);
    if (status != napi_ok) return status;
  }
  status = napi_set_named_property(env, texture_info, "colorSpace", color_space);
  if (status != napi_ok) return status;
  status = napi_set_named_property(env, root, "textureInfo", texture_info);
  if (status != napi_ok) return status;

  auto* retained = new (std::nothrow) std::shared_ptr<ElectronTextureFrame>(frame);
  if (retained == nullptr) return napi_generic_failure;
  napi_value released = nullptr;
  status = napi_create_function(
      env, "allReferencesReleased", NAPI_AUTO_LENGTH,
      [](napi_env callback_env, napi_callback_info callback_info) -> napi_value {
        void* data = nullptr;
        if (napi_get_cb_info(callback_env, callback_info, nullptr, nullptr, nullptr, &data) != napi_ok) return nullptr;
        napi_value undefined = nullptr;
        if (napi_get_undefined(callback_env, &undefined) != napi_ok) return nullptr;
        static_cast<std::shared_ptr<ElectronTextureFrame>*>(data)->reset();
        return undefined;
      },
      retained, &released);
  if (status != napi_ok) {
    delete retained;
    return status;
  }
  status = napi_add_finalizer(
      env, released, retained,
      [](napi_env, void* data, void*) { delete static_cast<std::shared_ptr<ElectronTextureFrame>*>(data); },
      nullptr, nullptr);
  if (status != napi_ok) {
    delete retained;
    return status;
  }
  status = napi_set_named_property(env, root, "allReferencesReleased", released);
  if (status != napi_ok) return status;
  *request = root;
  return napi_ok;
}
}  // namespace renodx::addons::dlss5::mgpu_phase1

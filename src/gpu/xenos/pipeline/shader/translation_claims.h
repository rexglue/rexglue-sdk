/**
 * @file        gpu/xenos/pipeline/shader/translation_claims.h
 * @brief       Lets one thread at a time translate the modifications of a shader.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <condition_variable>
#include <mutex>
#include <unordered_set>

namespace rex::gpu {

/**
 * Draw and creation threads translate through one of these. A shader is claimed by one thread at
 * a time, so its first valid translation stores the shader wide bindings before another
 * translation of it can start or return.
 */
class ShaderTranslationClaims {
 public:
  /**
   * Calls translate() unless the translation is already translated, holding the claim on shader
   * meanwhile, and waits while another thread holds it. translate() must mark the translation
   * translated on every path.
   *
   * @return True if this call ran translate().
   */
  template <typename Translation, typename Translate>
  bool TranslateOnce(const void* shader, Translation& translation, Translate&& translate) {
    if (translation.IsTranslated()) {
      return false;
    }
    {
      std::unique_lock<std::mutex> lock(mutex_);
      while (true) {
        // Read under the lock: a released claim has already published its translation.
        if (translation.IsTranslated()) {
          return false;
        }
        if (claimed_.insert(shader).second) {
          break;
        }
        released_.wait(lock);
      }
    }
    translate();
    {
      std::lock_guard<std::mutex> lock(mutex_);
      claimed_.erase(shader);
    }
    released_.notify_all();
    return true;
  }

  bool IsClaimed(const void* shader) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return claimed_.count(shader) != 0;
  }

 private:
  mutable std::mutex mutex_;
  std::condition_variable released_;
  std::unordered_set<const void*> claimed_;
};

/**
 * Whether a draw leaves translating its shaders to a pipeline creation thread and is skipped until
 * the pipeline exists. Only draws that would create their pipeline asynchronously qualify.
 *
 * @param async_shaders From draw_state::AreAsyncPipelineShadersAllowed.
 */
constexpr bool ShouldDeferShaderTranslation(bool async_translation, bool async_compilation,
                                            bool has_creation_threads, bool async_shaders,
                                            bool vertex_shader_translated,
                                            bool pixel_shader_translated) {
  return async_translation && async_compilation && has_creation_threads && async_shaders &&
         !(vertex_shader_translated && pixel_shader_translated);
}

}  // namespace rex::gpu

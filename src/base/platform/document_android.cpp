/**
 * @file        base/platform/document_android.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "base/platform/document_android.h"

#include <algorithm>
#include <cerrno>
#include <format>
#include <string>
#include <string_view>
#include <thread>

#include <jni.h>
#include <sys/stat.h>
#include <unistd.h>

#include <rex/logging/log_category.h>
#include <rex/string/text.h>
#include <rex/utility.h>

namespace rex::platform::detail {

namespace {

struct ActivityBinding {
  JavaVM* vm = nullptr;
  jclass activity = nullptr;
  jmethodID open_document = nullptr;
  jmethodID get_document_name = nullptr;
};

ActivityBinding& GetActivityBinding() {
  static ActivityBinding binding;
  return binding;
}

class Descriptor : public NonCopyable {
 public:
  explicit Descriptor(int value) : value_(value) {}
  ~Descriptor() {
    if (value_ >= 0) {
      close(value_);
    }
  }
  [[nodiscard]] int Get() const { return value_; }

 private:
  int value_;
};

// The caller may run on a fiber stack, which the Java runtime refuses to attach.
template <typename Call>
void CallJava(Call&& call) {
  const ActivityBinding& binding = GetActivityBinding();
  if (!binding.vm) {
    return;
  }
  std::thread([&] {
    JNIEnv* env = nullptr;
    if (binding.vm->AttachCurrentThread(&env, nullptr) != JNI_OK) {
      return;
    }
    call(env, binding);
    if (env->ExceptionCheck()) {
      env->ExceptionClear();
    }
    binding.vm->DetachCurrentThread();
  }).join();
}

Error DocumentError(std::string_view what, const std::filesystem::path& uri) {
  return Error(ErrorCategory::kIO,
               std::format("{} the document '{}'", what, string::PathToUTF8(uri)));
}

std::string GetDocumentName(const std::filesystem::path& uri) {
  std::string name;
  CallJava([&](JNIEnv* env, const ActivityBinding& binding) {
    jstring text = env->NewStringUTF(uri.c_str());
    if (!text) {
      return;
    }
    auto* bytes = static_cast<jbyteArray>(
        env->CallStaticObjectMethod(binding.activity, binding.get_document_name, text));
    if (env->ExceptionCheck() || !bytes) {
      return;
    }
    name.resize(static_cast<size_t>(env->GetArrayLength(bytes)));
    env->GetByteArrayRegion(bytes, 0, static_cast<jsize>(name.size()),
                            reinterpret_cast<jbyte*>(name.data()));
  });
  return name;
}

}  // namespace

int OpenDocument(const std::filesystem::path& uri, const char* mode) {
  int document = -1;
  CallJava([&](JNIEnv* env, const ActivityBinding& binding) {
    jstring text = env->NewStringUTF(uri.c_str());
    jstring access = env->NewStringUTF(mode);
    if (!text || !access) {
      return;
    }
    const jint opened =
        env->CallStaticIntMethod(binding.activity, binding.open_document, text, access);
    if (!env->ExceptionCheck()) {
      document = opened;
    }
  });
  if (document < 0) {
    REXLOG_ERROR("cannot open the document '{}'", string::PathToUTF8(uri));
    return -1;
  }
  struct stat status{};
  if (fstat(document, &status) != 0 || !S_ISREG(status.st_mode)) {
    REXLOG_ERROR("the document '{}' cannot be read at offsets, copy it to the device storage",
                 string::PathToUTF8(uri));
    close(document);
    return -1;
  }
  return document;
}

Result<HostFileInfo> GetDocumentInfo(const std::filesystem::path& uri) {
  const Descriptor document(OpenDocument(uri, "r"));
  struct stat status{};
  if (document.Get() < 0 || fstat(document.Get(), &status) != 0) {
    return Err<HostFileInfo>(DocumentError("cannot open", uri));
  }
  HostFileInfo info{.name = GetDocumentName(uri), .size = static_cast<u64>(status.st_size)};
  if (info.name.empty()) {
    info.name = string::PathToUTF8(uri.filename());
  }
  return info;
}

Result<std::vector<u8>> ReadDocument(const std::filesystem::path& uri, u64 offset, u64 length) {
  const Descriptor document(OpenDocument(uri, "r"));
  struct stat status{};
  if (document.Get() < 0 || fstat(document.Get(), &status) != 0) {
    return Err<std::vector<u8>>(DocumentError("cannot open", uri));
  }
  const u64 size = static_cast<u64>(status.st_size);
  if (offset > size) {
    return Err<std::vector<u8>>(DocumentError("offset is past the end of", uri));
  }
  const u64 available = size - offset;
  std::vector<u8> bytes(static_cast<size_t>(length == 0 ? available : std::min(length, available)));
  for (size_t done = 0; done < bytes.size();) {
    const ssize_t count = pread(document.Get(), bytes.data() + done, bytes.size() - done,
                                static_cast<off_t>(offset + done));
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count <= 0) {
      return Err<std::vector<u8>>(DocumentError("cannot read", uri));
    }
    done += static_cast<size_t>(count);
  }
  return bytes;
}

Result<void> WriteDocument(const std::filesystem::path& uri, std::span<const u8> data) {
  const Descriptor document(OpenDocument(uri, "wt"));
  if (document.Get() < 0) {
    return Err(DocumentError("cannot open", uri));
  }
  for (size_t done = 0; done < data.size();) {
    const ssize_t count = write(document.Get(), data.data() + done, data.size() - done);
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count <= 0) {
      return Err(DocumentError("cannot write", uri));
    }
    done += static_cast<size_t>(count);
  }
  if (fsync(document.Get()) != 0) {
    return Err(DocumentError("cannot flush", uri));
  }
  return Ok();
}

}  // namespace rex::platform::detail

extern "C" JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void* /*reserved*/) {
  auto& binding = rex::platform::detail::GetActivityBinding();
  JNIEnv* env = nullptr;
  if (binding.vm || vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) {
    return JNI_VERSION_1_6;
  }
  jclass activity = env->FindClass("dev/rexglue/app/ReXActivity");
  if (activity) {
    binding.open_document =
        env->GetStaticMethodID(activity, "openDocument", "(Ljava/lang/String;Ljava/lang/String;)I");
    binding.get_document_name =
        env->GetStaticMethodID(activity, "getDocumentName", "(Ljava/lang/String;)[B");
  }
  if (env->ExceptionCheck()) {
    env->ExceptionClear();
    return JNI_VERSION_1_6;
  }
  binding.activity = static_cast<jclass>(env->NewGlobalRef(activity));
  binding.vm = vm;
  return JNI_VERSION_1_6;
}

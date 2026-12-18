// SPDX-License-Identifier: GPL-3.0-or-later
#include "bridge/jvm_host.h"

#include <condition_variable>
#include <deque>
#include <future>
#include <limits>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#if defined(PLUSMC_HAS_JVM) && PLUSMC_HAS_JVM
#include <jni.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <dlfcn.h>
#endif
#endif

namespace mc::bridge {
namespace {
struct Result {
  bool ok = false;
  std::string value;
  std::string error;
  std::vector<PluginStatus> plugins;
  // Paper command answers only; other operations leave these empty.
  bool handled = false;
  std::vector<std::string> output;
  // Paper command-name and suggestion answers only.
  std::vector<std::string> rows;

  Result() = default;
  // The original four-field form stays the common one; the two Paper-command
  // fields are set after the call. An explicit constructor keeps the existing
  // `{ok, value, error, plugins}` initializers from warning about the new
  // fields on every call site.
  Result(bool ok_value, std::string value_text, std::string error_text,
         std::vector<PluginStatus> plugin_rows)
      : ok(ok_value), value(std::move(value_text)), error(std::move(error_text)),
        plugins(std::move(plugin_rows)) {}
};

bool deliver(Result result, std::string* reply, std::string* error) {
  if (reply)
    *reply = std::move(result.value);
  if (error)
    *error = std::move(result.error);
  return result.ok;
}

#if defined(PLUSMC_HAS_JVM) && PLUSMC_HAS_JVM
std::mutex process_jvm_mutex;
bool process_jvm_created = false;

// Clear a pending Java exception before making further JNI calls, preserving
// the exception's type/message without printing an unsolicited Java stack.
bool exception(JNIEnv* env, const char* operation, std::string* error) {
  if (!env->ExceptionCheck())
    return false;
  jthrowable thrown = env->ExceptionOccurred();
  env->ExceptionClear();
  *error = std::string(operation) + ": Java exception";
  jclass type = env->GetObjectClass(thrown);
  jmethodID describe = type ? env->GetMethodID(type, "toString", "()Ljava/lang/String;") : nullptr;
  if (!env->ExceptionCheck() && describe) {
    auto text = static_cast<jstring>(env->CallObjectMethod(thrown, describe));
    if (!env->ExceptionCheck() && text) {
      const char* chars = env->GetStringUTFChars(text, nullptr);
      if (chars) {
        *error = std::string(operation) + ": " + chars;
        env->ReleaseStringUTFChars(text, chars);
      }
      env->DeleteLocalRef(text);
    }
  }
  env->ExceptionClear();
  if (type)
    env->DeleteLocalRef(type);
  if (thrown)
    env->DeleteLocalRef(thrown);
  return true;
}

struct JavaRuntime {
  JavaVM* vm = nullptr;
  JNIEnv* env = nullptr;
  jclass bootstrap = nullptr;
  jclass string_class = nullptr;
  jstring utf8 = nullptr;
  jmethodID ping = nullptr;
  jmethodID plan_plugins = nullptr;
  jmethodID shutdown = nullptr;
  // Optional: absent in older bridge JARs and in the test fixtures that
  // replace Bootstrap. A missing method is a clear boot_paper() refusal, not
  // a startup failure for the bridge-only path.
  jmethodID boot_paper_method = nullptr;
  jmethodID stop_paper_method = nullptr;
  jmethodID ping_paper_method = nullptr;
  jmethodID join_paper_method = nullptr;
  jmethodID leave_paper_method = nullptr;
  jmethodID command_paper_method = nullptr;
  jmethodID commands_paper_method = nullptr;
  jmethodID suggest_paper_method = nullptr;
  jmethodID string_from_bytes = nullptr;
  jmethodID string_bytes = nullptr;

  jstring make_string(const std::string& value, std::string* error, const char* operation) {
    if (value.size() > static_cast<std::size_t>(std::numeric_limits<jsize>::max())) {
      *error = std::string(operation) + " exceeds Java string limit";
      return nullptr;
    }
    auto bytes = env->NewByteArray(static_cast<jsize>(value.size()));
    if (exception(env, operation, error) || !bytes)
      return nullptr;
    env->SetByteArrayRegion(bytes, 0, static_cast<jsize>(value.size()),
                            reinterpret_cast<const jbyte*>(value.data()));
    if (exception(env, operation, error))
      return nullptr;
    auto result =
        static_cast<jstring>(env->NewObject(string_class, string_from_bytes, bytes, utf8));
    if (exception(env, operation, error) || !result)
      return nullptr;
    env->DeleteLocalRef(bytes);
    return result;
  }

  bool read_string(jstring value, std::string* output, std::string* error, const char* operation) {
    if (!value) {
      *error = std::string(operation) + " returned a null string";
      return false;
    }
    auto bytes = static_cast<jbyteArray>(env->CallObjectMethod(value, string_bytes, utf8));
    if (exception(env, operation, error) || !bytes)
      return false;
    const jsize length = env->GetArrayLength(bytes);
    if (exception(env, operation, error))
      return false;
    output->resize(static_cast<std::size_t>(length));
    env->GetByteArrayRegion(bytes, 0, length, reinterpret_cast<jbyte*>(output->data()));
    if (exception(env, operation, error))
      return false;
    env->DeleteLocalRef(bytes);
    return true;
  }

  bool read_string_array(jobjectArray rows, std::vector<std::string>* values, std::string* error,
                         const char* operation, jsize max_count, const char* too_many_error) {
    const jsize count = env->GetArrayLength(rows);
    if (exception(env, operation, error))
      return false;
    if (count < 0 || count > max_count) {
      *error = too_many_error;
      return false;
    }
    values->clear();
    values->reserve(static_cast<std::size_t>(count));
    for (jsize index = 0; index < count; ++index) {
      jobject row = env->GetObjectArrayElement(rows, index);
      std::string text;
      const bool is_string = row != nullptr && env->IsInstanceOf(row, string_class);
      const bool ok =
          is_string ? read_string(static_cast<jstring>(row), &text, error, operation)
                    : ((*error = std::string(operation) + " contains a non-string entry"), false);
      if (row)
        env->DeleteLocalRef(row);
      if (!ok)
        return false;
      values->push_back(std::move(text));
    }
    return true;
  }
#ifdef _WIN32
  HMODULE library = nullptr;
#else
  void* library = nullptr;
#endif
  bool started = false;
  bool created = false;
  // Paper's non-daemon pools (dimension I/O, async scheduler, a scheduled
  // executor) ignore interrupts, and its own exit path is patched out. Once
  // Paper has booted, DestroyJavaVM cannot finish, so the host keeps the one
  // JVM lifetime and detaches its thread instead. The process exits when the
  // native host does.
  bool paper_booted = false;

  Result call(const std::string& input) {
    Result result;
    if (input.size() > static_cast<std::size_t>(std::numeric_limits<jsize>::max())) {
      result.error = "bridge ping input exceeds Java array limit";
      return result;
    }
    if (env->PushLocalFrame(8) < 0) {
      exception(env, "bridge ping local frame", &result.error);
      if (result.error.empty())
        result.error = "cannot allocate bridge ping local frame";
      return result;
    }
    // String(byte[], UTF-8) and getBytes(UTF-8) preserve standard UTF-8,
    // supplementary characters and embedded NUL, unlike JNI modified UTF-8.
    auto bytes = env->NewByteArray(static_cast<jsize>(input.size()));
    if (!exception(env, "bridge ping input", &result.error) && bytes) {
      env->SetByteArrayRegion(bytes, 0, static_cast<jsize>(input.size()),
                              reinterpret_cast<const jbyte*>(input.data()));
      if (!exception(env, "bridge ping input", &result.error)) {
        jobject argument = env->NewObject(string_class, string_from_bytes, bytes, utf8);
        if (!exception(env, "bridge ping string", &result.error) && argument) {
          jobject response = env->CallStaticObjectMethod(bootstrap, ping, argument);
          if (!exception(env, "bridge Bootstrap.ping", &result.error) && response) {
            auto output =
                static_cast<jbyteArray>(env->CallObjectMethod(response, string_bytes, utf8));
            if (!exception(env, "bridge ping response", &result.error) && output) {
              const jsize length = env->GetArrayLength(output);
              result.value.resize(static_cast<std::size_t>(length));
              env->GetByteArrayRegion(output, 0, length,
                                      reinterpret_cast<jbyte*>(result.value.data()));
              result.ok = !exception(env, "bridge ping response bytes", &result.error);
            }
          }
        }
      }
    }
    env->PopLocalFrame(nullptr);
    if (!result.ok && result.error.empty())
      result.error = "bridge Bootstrap.ping returned null";
    return result;
  }

  Result plan(const std::vector<PluginDescriptor>& plugins) {
    Result result;
    if (plugins.size() > static_cast<std::size_t>(std::numeric_limits<jsize>::max() / 3)) {
      result.error = "bridge plugin plan exceeds Java array limit";
      return result;
    }
    if (env->PushLocalFrame(16) < 0) {
      exception(env, "bridge plugin plan local frame", &result.error);
      if (result.error.empty())
        result.error = "cannot allocate bridge plugin plan local frame";
      return result;
    }
    const auto count = static_cast<jsize>(plugins.size());
    auto names = env->NewObjectArray(count, string_class, nullptr);
    auto versions = env->NewObjectArray(count, string_class, nullptr);
    auto mains = env->NewObjectArray(count, string_class, nullptr);
    auto jars = env->NewObjectArray(count, string_class, nullptr);
    auto kinds = env->NewBooleanArray(count);
    bool ready = !exception(env, "allocate bridge plugin plan arrays", &result.error) && names &&
                 versions && mains && jars && kinds;
    if (ready) {
      for (jsize index = 0; index < count && ready; ++index) {
        const auto& plugin = plugins[static_cast<std::size_t>(index)];
        const std::string jar = plugin.jar.string();
        jstring fields[4] = {
            make_string(plugin.name, &result.error, "bridge plugin name"),
            make_string(plugin.version, &result.error, "bridge plugin version"),
            make_string(plugin.main_class, &result.error, "bridge plugin main class"),
            make_string(jar, &result.error, "bridge plugin JAR path")};
        if (!fields[0] || !fields[1] || !fields[2] || !fields[3]) {
          for (jstring field : fields)
            if (field)
              env->DeleteLocalRef(field);
          ready = false;
          break;
        }
        env->SetObjectArrayElement(names, index, fields[0]);
        env->SetObjectArrayElement(versions, index, fields[1]);
        env->SetObjectArrayElement(mains, index, fields[2]);
        env->SetObjectArrayElement(jars, index, fields[3]);
        const jboolean paper = plugin.paper ? JNI_TRUE : JNI_FALSE;
        env->SetBooleanArrayRegion(kinds, index, 1, &paper);
        for (jstring field : fields)
          env->DeleteLocalRef(field);
        if (exception(env, "marshal bridge plugin plan", &result.error))
          ready = false;
      }
    }
    if (ready) {
      auto rows = static_cast<jobjectArray>(env->CallStaticObjectMethod(
          bootstrap, plan_plugins, names, versions, mains, jars, kinds));
      if (!exception(env, "bridge Bootstrap.planPlugins", &result.error) && rows) {
        const jsize row_count = env->GetArrayLength(rows);
        if (!exception(env, "read bridge plugin plan result", &result.error) &&
            row_count == count * 3) {
          result.plugins.reserve(plugins.size());
          for (jsize index = 0; index < count; ++index) {
            PluginStatus status;
            jstring name = static_cast<jstring>(env->GetObjectArrayElement(rows, index * 3));
            jstring state = static_cast<jstring>(env->GetObjectArrayElement(rows, index * 3 + 1));
            jstring reason = static_cast<jstring>(env->GetObjectArrayElement(rows, index * 3 + 2));
            const bool decoded =
                !exception(env, "read bridge plugin result row", &result.error) &&
                read_string(name, &status.name, &result.error, "decode bridge plugin name") &&
                read_string(state, &status.state, &result.error, "decode bridge plugin state") &&
                read_string(reason, &status.reason, &result.error, "decode bridge plugin reason");
            if (name)
              env->DeleteLocalRef(name);
            if (state)
              env->DeleteLocalRef(state);
            if (reason)
              env->DeleteLocalRef(reason);
            if (!decoded)
              break;
            const auto& expected = plugins[static_cast<std::size_t>(index)];
            if (status.name != expected.name ||
                (status.state != "NOT_ENABLED" && status.state != "FAILED" &&
                 status.state != "ENABLED") ||
                status.reason.empty()) {
              result.error = "bridge Bootstrap.planPlugins returned an invalid result row";
              break;
            }
            result.plugins.push_back(std::move(status));
          }
          result.ok = result.plugins.size() == plugins.size();
        } else if (result.error.empty()) {
          result.error = "bridge Bootstrap.planPlugins returned an invalid result length";
        }
        if (rows)
          env->DeleteLocalRef(rows);
      } else if (result.error.empty()) {
        result.error = "bridge Bootstrap.planPlugins returned null";
      }
    }
    env->PopLocalFrame(nullptr);
    return result;
  }

  Result boot(const PaperBootOptions& options) {
    Result result;
    if (!boot_paper_method) {
      result.error = "bridge runtime has no Paper boot support; rebuild the bridge JAR";
      return result;
    }
    // Any attempt may leave Paper's non-daemon pools behind, so never try to
    // destroy this JVM afterwards, even when the boot reports a failure.
    paper_booted = true;
    if (env->PushLocalFrame(8) < 0) {
      exception(env, "Paper boot local frame", &result.error);
      if (result.error.empty())
        result.error = "cannot allocate Paper boot local frame";
      return result;
    }
    jstring fields[5] = {
        make_string(options.server_jar.string(), &result.error, "Paper server JAR path"),
        make_string(options.libraries.string(), &result.error, "Paper libraries path"),
        make_string(options.patch_dir.string(), &result.error, "Paper patch path"),
        make_string(options.plugins_dir.string(), &result.error, "Paper plugins path"),
        make_string(options.data_dir.string(), &result.error, "Paper data path")};
    bool ready = fields[0] && fields[1] && fields[2] && fields[3] && fields[4];
    if (ready) {
      jobject response = env->CallStaticObjectMethod(bootstrap, boot_paper_method, fields[0],
                                                     fields[1], fields[2], fields[3], fields[4]);
      if (!exception(env, "bridge Bootstrap.bootPaper", &result.error) && response) {
        ready = read_string(static_cast<jstring>(response), &result.value, &result.error,
                            "decode Paper boot status");
        if (ready) {
          if (result.value.rfind("paper:READY", 0) != 0) {
            result.error = "Paper boot returned an incompatible status: " + result.value;
            ready = false;
          } else {
            result.ok = true;
          }
        }
      }
    }
    for (jstring field : fields)
      if (field)
        env->DeleteLocalRef(field);
    if (!result.ok && result.error.empty())
      result.error = "bridge Bootstrap.bootPaper returned null";
    env->PopLocalFrame(nullptr);
    return result;
  }

  Result ping_paper(const std::string& motd, int online, int max, int protocol,
                    const std::string& version) {
    Result result;
    if (!ping_paper_method) {
      result.error = "bridge runtime has no Paper ping support; rebuild the bridge JAR";
      return result;
    }
    if (env->PushLocalFrame(8) < 0) {
      exception(env, "Paper ping local frame", &result.error);
      if (result.error.empty())
        result.error = "cannot allocate Paper ping local frame";
      return result;
    }
    jstring motd_string = make_string(motd, &result.error, "Paper ping MOTD");
    jstring version_string = make_string(version, &result.error, "Paper ping version");
    if (motd_string && version_string) {
      jobject response = env->CallStaticObjectMethod(bootstrap, ping_paper_method, motd_string,
                                                     online, max, protocol, version_string);
      if (!exception(env, "bridge Bootstrap.pingPaper", &result.error) && response) {
        result.ok = read_string(static_cast<jstring>(response), &result.value, &result.error,
                                "decode Paper ping MOTD");
      }
    }
    if (motd_string)
      env->DeleteLocalRef(motd_string);
    if (version_string)
      env->DeleteLocalRef(version_string);
    if (!result.ok && result.error.empty())
      result.error = "bridge Bootstrap.pingPaper returned null";
    env->PopLocalFrame(nullptr);
    return result;
  }

  Result command_paper(const std::string& name, const std::string& uuid, const std::string& line) {
    Result result;
    if (!command_paper_method) {
      result.error = "bridge runtime has no Paper command support; rebuild the bridge JAR";
      return result;
    }
    if (line.size() > 4096) {
      result.error = "Paper command line exceeds 4096 bytes";
      return result;
    }
    if (env->PushLocalFrame(16) < 0) {
      exception(env, "Paper command local frame", &result.error);
      if (result.error.empty())
        result.error = "cannot allocate Paper command local frame";
      return result;
    }
    jstring name_string = make_string(name, &result.error, "Paper command player name");
    jstring uuid_string = make_string(uuid, &result.error, "Paper command player UUID");
    jstring line_string = make_string(line, &result.error, "Paper command line");
    if (name_string && uuid_string && line_string) {
      jobject response = env->CallStaticObjectMethod(bootstrap, command_paper_method, name_string,
                                                     uuid_string, line_string);
      if (!exception(env, "bridge Bootstrap.commandPaper", &result.error) && response) {
        auto rows = static_cast<jobjectArray>(response);
        const jsize count = env->GetArrayLength(rows);
        if (exception(env, "read Paper command result length", &result.error)) {
          // The exception message is already set.
        } else if (count < 1) {
          result.error = "Paper command returned no status line";
        } else if (count > 256) {
          result.error = "Paper command returned more than 256 lines";
        } else {
          std::string status;
          jobject first_row = env->GetObjectArrayElement(rows, 0);
          const bool first_is_string =
              first_row != nullptr && env->IsInstanceOf(first_row, string_class);
          jstring first = first_is_string ? static_cast<jstring>(first_row) : nullptr;
          const bool status_ok =
              !exception(env, "read Paper command status", &result.error) &&
              (first_is_string
                   ? read_string(first, &status, &result.error, "decode Paper command status")
                   : (result.error = "Paper command status line is not a string", false));
          if (first_row)
            env->DeleteLocalRef(first_row);
          if (status_ok) {
            constexpr std::string_view kPrefix = "paper:COMMAND handled=";
            if (status.rfind(kPrefix, 0) != 0) {
              result.error = "Paper command returned an incompatible status: " + status;
            } else {
              const std::string flag = status.substr(kPrefix.size());
              if (flag == "true") {
                result.handled = true;
              } else if (flag != "false") {
                result.error = "Paper command status has an invalid handled flag: " + status;
              }
              if (result.error.empty()) {
                result.ok = true;
                for (jsize index = 1; index < count && result.ok; ++index) {
                  jobject row_object = env->GetObjectArrayElement(rows, index);
                  std::string text;
                  if (row_object != nullptr && env->IsInstanceOf(row_object, string_class) &&
                      read_string(static_cast<jstring>(row_object), &text, &result.error,
                                  "decode Paper command output line")) {
                    result.output.push_back(std::move(text));
                  } else {
                    result.ok = false;
                    if (result.error.empty())
                      result.error = row_object == nullptr
                                         ? "Paper command output contains a null line"
                                         : "Paper command output line is not a string";
                  }
                  if (row_object)
                    env->DeleteLocalRef(row_object);
                }
              }
            }
          }
        }
        env->DeleteLocalRef(rows);
      } else if (result.error.empty()) {
        result.error = "bridge Bootstrap.commandPaper returned null";
      }
    }
    if (name_string)
      env->DeleteLocalRef(name_string);
    if (uuid_string)
      env->DeleteLocalRef(uuid_string);
    if (line_string)
      env->DeleteLocalRef(line_string);
    env->PopLocalFrame(nullptr);
    return result;
  }

  Result join_paper(const std::string& name, const std::string& uuid) {
    Result result;
    if (!join_paper_method) {
      result.error = "bridge runtime has no Paper join support; rebuild the bridge JAR";
      return result;
    }
    if (env->PushLocalFrame(8) < 0) {
      exception(env, "Paper join local frame", &result.error);
      if (result.error.empty())
        result.error = "cannot allocate Paper join local frame";
      return result;
    }
    jstring name_string = make_string(name, &result.error, "Paper join player name");
    jstring uuid_string = make_string(uuid, &result.error, "Paper join player UUID");
    if (name_string && uuid_string) {
      jobject response =
          env->CallStaticObjectMethod(bootstrap, join_paper_method, name_string, uuid_string);
      if (!exception(env, "bridge Bootstrap.joinPaper", &result.error) && response) {
        result.ok = read_string(static_cast<jstring>(response), &result.value, &result.error,
                                "decode Paper join status");
        if (result.ok && result.value.rfind("paper:JOIN", 0) != 0) {
          result.error = "Paper join returned an incompatible status: " + result.value;
          result.ok = false;
        }
      }
    }
    if (name_string)
      env->DeleteLocalRef(name_string);
    if (uuid_string)
      env->DeleteLocalRef(uuid_string);
    if (!result.ok && result.error.empty())
      result.error = "bridge Bootstrap.joinPaper returned null";
    env->PopLocalFrame(nullptr);
    return result;
  }

  Result leave_paper(const std::string& name, const std::string& uuid) {
    Result result;
    if (!leave_paper_method) {
      result.error = "bridge runtime has no Paper quit support; rebuild the bridge JAR";
      return result;
    }
    if (env->PushLocalFrame(8) < 0) {
      exception(env, "Paper quit local frame", &result.error);
      if (result.error.empty())
        result.error = "cannot allocate Paper quit local frame";
      return result;
    }
    jstring name_string = make_string(name, &result.error, "Paper quit player name");
    jstring uuid_string = make_string(uuid, &result.error, "Paper quit player UUID");
    if (name_string && uuid_string) {
      jobject response =
          env->CallStaticObjectMethod(bootstrap, leave_paper_method, name_string, uuid_string);
      if (!exception(env, "bridge Bootstrap.leavePaper", &result.error) && response) {
        result.ok = read_string(static_cast<jstring>(response), &result.value, &result.error,
                                "decode Paper quit status");
        if (result.ok && result.value.rfind("paper:LEAVE", 0) != 0) {
          result.error = "Paper quit returned an incompatible status: " + result.value;
          result.ok = false;
        }
      }
    }
    if (name_string)
      env->DeleteLocalRef(name_string);
    if (uuid_string)
      env->DeleteLocalRef(uuid_string);
    if (!result.ok && result.error.empty())
      result.error = "bridge Bootstrap.leavePaper returned null";
    env->PopLocalFrame(nullptr);
    return result;
  }

  Result commands_paper() {
    Result result;
    if (!commands_paper_method) {
      result.error = "bridge runtime has no Paper command-list support; rebuild the bridge JAR";
      return result;
    }
    if (env->PushLocalFrame(8) < 0) {
      exception(env, "Paper command-list local frame", &result.error);
      if (result.error.empty())
        result.error = "cannot allocate Paper command-list local frame";
      return result;
    }
    jobject response = env->CallStaticObjectMethod(bootstrap, commands_paper_method);
    if (!exception(env, "bridge Bootstrap.commandsPaper", &result.error) && response) {
      result.ok = read_string_array(static_cast<jobjectArray>(response), &result.rows,
                                    &result.error, "decode Paper command name", 1024,
                                    "Paper command list returned more than 1024 names");
    } else if (result.error.empty()) {
      result.error = "bridge Bootstrap.commandsPaper returned null";
    }
    env->PopLocalFrame(nullptr);
    return result;
  }

  Result suggest_paper(const std::string& name, const std::string& uuid, const std::string& line) {
    Result result;
    if (!suggest_paper_method) {
      result.error = "bridge runtime has no Paper suggestion support; rebuild the bridge JAR";
      return result;
    }
    if (line.size() > 4096) {
      result.error = "Paper suggestion line exceeds 4096 bytes";
      return result;
    }
    if (env->PushLocalFrame(16) < 0) {
      exception(env, "Paper suggestion local frame", &result.error);
      if (result.error.empty())
        result.error = "cannot allocate Paper suggestion local frame";
      return result;
    }
    jstring name_string = make_string(name, &result.error, "Paper suggestion player name");
    jstring uuid_string = make_string(uuid, &result.error, "Paper suggestion player UUID");
    jstring line_string = make_string(line, &result.error, "Paper suggestion line");
    if (name_string && uuid_string && line_string) {
      jobject response = env->CallStaticObjectMethod(bootstrap, suggest_paper_method, name_string,
                                                     uuid_string, line_string);
      if (!exception(env, "bridge Bootstrap.suggestPaper", &result.error) && response) {
        result.ok = read_string_array(static_cast<jobjectArray>(response), &result.rows,
                                      &result.error, "decode Paper suggestion", 128,
                                      "Paper suggestion list returned more than 128 values");
      } else if (result.error.empty()) {
        result.error = "bridge Bootstrap.suggestPaper returned null";
      }
    }
    if (name_string)
      env->DeleteLocalRef(name_string);
    if (uuid_string)
      env->DeleteLocalRef(uuid_string);
    if (line_string)
      env->DeleteLocalRef(line_string);
    env->PopLocalFrame(nullptr);
    return result;
  }

  Result stop_paper() {
    Result result;
    if (!stop_paper_method) {
      result.error = "bridge runtime has no Paper boot support; rebuild the bridge JAR";
      return result;
    }
    jobject response = env->CallStaticObjectMethod(bootstrap, stop_paper_method);
    if (exception(env, "bridge Bootstrap.stopPaper", &result.error) || !response) {
      if (result.error.empty())
        result.error = "bridge Bootstrap.stopPaper returned null";
      return result;
    }
    if (read_string(static_cast<jstring>(response), &result.value, &result.error,
                    "decode Paper stop status")) {
      if (result.value.rfind("paper:STOPPED", 0) != 0) {
        result.error = "Paper stop returned an incompatible status: " + result.value;
      } else {
        result.ok = true;
      }
    }
    return result;
  }

  Result initialize(const JvmOptions& options) {
    Result result;
    std::error_code ec;
    const auto home = std::filesystem::absolute(options.java_home, ec);
    if (options.java_home.empty() || ec || !std::filesystem::is_directory(home, ec)) {
      result.error = "bridge JDK home is not a directory: " + options.java_home.string();
      return result;
    }
    const auto jar = std::filesystem::absolute(options.classpath, ec);
    if (options.classpath.empty() || ec || !std::filesystem::is_regular_file(jar, ec)) {
      result.error = "bridge bootstrap JAR is not a regular file: " + options.classpath.string();
      return result;
    }
#ifdef _WIN32
    const auto path = home / "bin" / "server" / "jvm.dll";
#elif defined(__APPLE__)
    const auto path = home / "lib" / "server" / "libjvm.dylib";
#else
    const auto path = home / "lib" / "server" / "libjvm.so";
#endif
    if (!std::filesystem::is_regular_file(path, ec)) {
      result.error = "bridge JDK has no JVM library: " + path.string();
      return result;
    }
    std::lock_guard process_lock(process_jvm_mutex);
    if (process_jvm_created) {
      result.error =
          "a JVM has already been created in this process; restart the server to start another";
      return result;
    }
#ifdef _WIN32
    library = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    auto create = library ? reinterpret_cast<jint(JNICALL*)(JavaVM**, void**, void*)>(
                                GetProcAddress(library, "JNI_CreateJavaVM"))
                          : nullptr;
#else
    library = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    auto create = library ? reinterpret_cast<jint(JNICALL*)(JavaVM**, void**, void*)>(
                                dlsym(library, "JNI_CreateJavaVM"))
                          : nullptr;
#endif
    if (!create) {
      result.error = "cannot load JNI_CreateJavaVM from " + path.string();
#ifndef _WIN32
      if (const char* detail = dlerror())
        result.error += ": " + std::string(detail);
#endif
      return result;
    }
    std::string classpath = "-Djava.class.path=" + jar.string();
    // The server owns signals. HotSpot must not replace its handlers.
    std::string reduced_signals = "-Xrs";
    std::string paper_boot_property;
    if (!options.paper_boot_jar.empty()) {
      const auto paper = std::filesystem::absolute(options.paper_boot_jar, ec);
      if (ec || !std::filesystem::is_regular_file(paper, ec)) {
        result.error =
            "bridge Paper boot JAR is not a regular file: " + options.paper_boot_jar.string();
        return result;
      }
      paper_boot_property = "-Dplusmc.bridge.paper-boot=" + paper.string();
    }
    std::string user_dir_property;
    if (!options.paper_data_dir.empty()) {
      const auto data = std::filesystem::absolute(options.paper_data_dir, ec);
      if (ec) {
        result.error =
            "cannot resolve the Paper data directory: " + options.paper_data_dir.string();
        return result;
      }
      std::filesystem::create_directories(data, ec);
      if (ec || !std::filesystem::is_directory(data, ec)) {
        result.error = "cannot create the Paper data directory: " + data.string();
        return result;
      }
      user_dir_property = "-Duser.dir=" + data.string();
    }
    std::vector<std::string> option_storage{classpath, reduced_signals};
    if (!paper_boot_property.empty())
      option_storage.push_back(paper_boot_property);
    if (!user_dir_property.empty())
      option_storage.push_back(user_dir_property);
    std::vector<JavaVMOption> vm_options(option_storage.size());
    for (std::size_t index = 0; index < option_storage.size(); ++index)
      vm_options[index].optionString = option_storage[index].data();
    JavaVMInitArgs args{};
    args.version = JNI_VERSION_1_8;
    args.nOptions = static_cast<jint>(vm_options.size());
    args.options = vm_options.data();
    args.ignoreUnrecognized = JNI_FALSE;
    const jint status = create(&vm, reinterpret_cast<void**>(&env), &args);
    if (status != JNI_OK || !vm || !env) {
      result.error = "JNI_CreateJavaVM failed with status " + std::to_string(status);
      return result;
    }
    process_jvm_created = true;
    created = true;
    bootstrap = env->FindClass("org/plusmc/bridge/Bootstrap");
    if (exception(env, "load bridge Bootstrap", &result.error) || !bootstrap)
      return result;
    const auto start = env->GetStaticMethodID(bootstrap, "start", "()V");
    if (exception(env, "find bridge Bootstrap.start", &result.error) || !start)
      return result;
    ping = env->GetStaticMethodID(bootstrap, "ping", "(Ljava/lang/String;)Ljava/lang/String;");
    if (exception(env, "find bridge Bootstrap.ping", &result.error) || !ping)
      return result;
    plan_plugins = env->GetStaticMethodID(bootstrap, "planPlugins",
                                          "([Ljava/lang/String;[Ljava/lang/String;[Ljava/lang/"
                                          "String;[Ljava/lang/String;[Z)[Ljava/lang/String;");
    if (exception(env, "find bridge Bootstrap.planPlugins", &result.error) || !plan_plugins)
      return result;
    shutdown = env->GetStaticMethodID(bootstrap, "shutdown", "()V");
    if (exception(env, "find bridge Bootstrap.shutdown", &result.error) || !shutdown)
      return result;
    boot_paper_method = env->GetStaticMethodID(
        bootstrap, "bootPaper",
        "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;"
        "Ljava/lang/String;)Ljava/lang/String;");
    if (env->ExceptionCheck()) {
      env->ExceptionClear();
      boot_paper_method = nullptr;
    }
    stop_paper_method = env->GetStaticMethodID(bootstrap, "stopPaper", "()Ljava/lang/String;");
    if (env->ExceptionCheck()) {
      env->ExceptionClear();
      stop_paper_method = nullptr;
    }
    ping_paper_method = env->GetStaticMethodID(
        bootstrap, "pingPaper", "(Ljava/lang/String;IIILjava/lang/String;)Ljava/lang/String;");
    if (env->ExceptionCheck()) {
      env->ExceptionClear();
      ping_paper_method = nullptr;
    }
    join_paper_method = env->GetStaticMethodID(
        bootstrap, "joinPaper", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;");
    if (env->ExceptionCheck()) {
      env->ExceptionClear();
      join_paper_method = nullptr;
    }
    leave_paper_method = env->GetStaticMethodID(
        bootstrap, "leavePaper", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;");
    if (env->ExceptionCheck()) {
      env->ExceptionClear();
      leave_paper_method = nullptr;
    }
    // Optional like the other Paper entry points: an older bridge JAR or a
    // test fixture must still start the bridge-only runtime.
    command_paper_method = env->GetStaticMethodID(
        bootstrap, "commandPaper",
        "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)[Ljava/lang/String;");
    if (env->ExceptionCheck()) {
      env->ExceptionClear();
      command_paper_method = nullptr;
    }
    commands_paper_method =
        env->GetStaticMethodID(bootstrap, "commandsPaper", "()[Ljava/lang/String;");
    if (env->ExceptionCheck()) {
      env->ExceptionClear();
      commands_paper_method = nullptr;
    }
    suggest_paper_method = env->GetStaticMethodID(
        bootstrap, "suggestPaper",
        "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)[Ljava/lang/String;");
    if (env->ExceptionCheck()) {
      env->ExceptionClear();
      suggest_paper_method = nullptr;
    }
    string_class = env->FindClass("java/lang/String");
    if (exception(env, "find Java String", &result.error) || !string_class)
      return result;
    string_from_bytes = env->GetMethodID(string_class, "<init>", "([BLjava/lang/String;)V");
    if (exception(env, "find Java String constructor", &result.error) || !string_from_bytes)
      return result;
    string_bytes = env->GetMethodID(string_class, "getBytes", "(Ljava/lang/String;)[B");
    if (exception(env, "find Java String.getBytes", &result.error) || !string_bytes)
      return result;
    utf8 = env->NewStringUTF("UTF-8");
    if (exception(env, "create Java UTF-8 charset", &result.error) || !utf8)
      return result;
    // shutdown must also run if start partially initializes and then throws.
    started = true;
    env->CallStaticVoidMethod(bootstrap, start);
    if (exception(env, "bridge Bootstrap.start", &result.error))
      return result;
    result = call("ready");
    if (result.ok && result.value != "plusmc-bridge:ready") {
      result.ok = false;
      result.error = "bridge Bootstrap.ping returned an incompatible handshake";
    }
    return result;
  }

  std::string close() {
    std::string error;
    if (env && started) {
      started = false;
      env->CallStaticVoidMethod(bootstrap, shutdown);
      // Destruction must still proceed if bridge shutdown itself fails.
      exception(env, "bridge Bootstrap.shutdown", &error);
    }
    if (vm) {
      if (paper_booted) {
        // Paper has saved and stopped. Its idle non-daemon pools keep the VM
        // alive and ignore interrupts, so destroying the JVM here would hang
        // forever. Detach the host thread and leave the one JVM lifetime in
        // place; the process ends when the native host does.
        vm->DetachCurrentThread();
        vm = nullptr;
        env = nullptr;
      } else {
        const jint status = vm->DestroyJavaVM();
        vm = nullptr;
        env = nullptr;
        if (status != JNI_OK) {
          if (!error.empty())
            error += "; ";
          error += "DestroyJavaVM failed with status " + std::to_string(status);
        }
      }
      // HotSpot may retain native state after destruction: never dlclose a
      // successfully created VM's library, nor attempt to create a second VM.
    }
    if (library && !created) {
#ifdef _WIN32
      FreeLibrary(library);
#else
      dlclose(library);
#endif
      library = nullptr;
    }
    return error;
  }

  ~JavaRuntime() {
    // The worker calls close() explicitly so diagnostics reach the caller.
    // This fallback also covers native exceptions during bootstrap or ping.
    if (vm || (library && !created))
      close();
  }
};
#endif
} // namespace

struct JvmHost::Impl {
  mutable std::mutex mutex;
  std::mutex lifecycle;
  std::condition_variable wake;
  std::thread worker;
  bool accepting = false;
  bool stopping = false;
  // One Paper boot per JVM lifetime, even after a failed attempt: Paper's
  // pools cannot be stopped reliably, so a retry would start a second server.
  bool paper_requested = false;
  // Pings that are on the worker or queued and not answered yet. A caller that
  // times out leaves its call in the queue, so this only drops when the worker
  // resolves it. Guarded by `mutex`.
  std::size_t outstanding_paper_pings = 0;
  std::string shutdown_error;
  struct Call {
    enum class Kind {
      Ping,
      Plan,
      PaperBoot,
      PaperStop,
      PaperPing,
      PaperJoin,
      PaperLeave,
      PaperCommand,
      PaperCommands,
      PaperSuggest
    } kind = Kind::Ping;
    std::string input;
    std::string command;
    std::vector<PluginDescriptor> plugins;
    PaperBootOptions paper;
    std::string motd;
    std::string version;
    std::string name;
    std::string uuid;
    int online = 0;
    int max = 20;
    int protocol = 0;
    std::promise<Result> result;
  };
  std::deque<Call> calls;

#if defined(PLUSMC_HAS_JVM) && PLUSMC_HAS_JVM
  void run(JvmOptions options, std::promise<Result> startup) {
    bool startup_delivered = false;
    Result initialized;
    std::string teardown_error;
    try {
      // Runtime is scoped inside this worker, including every failure path.
      JavaRuntime runtime;
      initialized = runtime.initialize(options);
      if (initialized.ok) {
        {
          std::lock_guard lock(mutex);
          accepting = true;
        }
        startup.set_value(initialized);
        startup_delivered = true;
        for (;;) {
          Call call;
          {
            std::unique_lock lock(mutex);
            wake.wait(lock, [&] { return stopping || !calls.empty(); });
            if (calls.empty() && stopping)
              break;
            call = std::move(calls.front());
            calls.pop_front();
          }
          Result outcome;
          try {
            switch (call.kind) {
            case Call::Kind::Plan:
              outcome = runtime.plan(call.plugins);
              break;
            case Call::Kind::PaperBoot:
              outcome = runtime.boot(call.paper);
              break;
            case Call::Kind::PaperStop:
              outcome = runtime.stop_paper();
              break;
            case Call::Kind::PaperPing:
              outcome =
                  runtime.ping_paper(call.motd, call.online, call.max, call.protocol, call.version);
              break;
            case Call::Kind::PaperJoin:
              outcome = runtime.join_paper(call.name, call.uuid);
              break;
            case Call::Kind::PaperLeave:
              outcome = runtime.leave_paper(call.name, call.uuid);
              break;
            case Call::Kind::PaperCommand:
              outcome = runtime.command_paper(call.name, call.uuid, call.command);
              break;
            case Call::Kind::PaperCommands:
              outcome = runtime.commands_paper();
              break;
            case Call::Kind::PaperSuggest:
              outcome = runtime.suggest_paper(call.name, call.uuid, call.command);
              break;
            default:
              outcome = runtime.call(call.input);
              break;
            }
          } catch (const std::exception& e) {
            std::string operation = "bridge ping failed: ";
            if (call.kind == Call::Kind::Plan)
              operation = "bridge plugin plan failed: ";
            else if (call.kind == Call::Kind::PaperBoot)
              operation = "bridge Paper boot failed: ";
            else if (call.kind == Call::Kind::PaperStop)
              operation = "bridge Paper stop failed: ";
            else if (call.kind == Call::Kind::PaperPing)
              operation = "bridge Paper ping failed: ";
            else if (call.kind == Call::Kind::PaperJoin)
              operation = "bridge Paper join failed: ";
            else if (call.kind == Call::Kind::PaperLeave)
              operation = "bridge Paper quit failed: ";
            else if (call.kind == Call::Kind::PaperCommand)
              operation = "bridge Paper command failed: ";
            else if (call.kind == Call::Kind::PaperCommands)
              operation = "bridge Paper command list failed: ";
            else if (call.kind == Call::Kind::PaperSuggest)
              operation = "bridge Paper suggestion failed: ";
            outcome = {false, {}, operation + e.what(), {}};
          }
          if (call.kind == Call::Kind::PaperPing) {
            // Free the slot before the answer is visible, so a caller that sees
            // a reply can send the next ping without a false "queue is full".
            std::lock_guard lock(mutex);
            if (outstanding_paper_pings > 0)
              --outstanding_paper_pings;
          }
          call.result.set_value(std::move(outcome));
        }
      }
      teardown_error = runtime.close();
    } catch (const std::exception& e) {
      initialized = {false, {}, std::string("bridge JVM host failed: ") + e.what(), {}};
    }
    {
      std::lock_guard lock(mutex);
      accepting = false;
      shutdown_error = teardown_error;
      for (auto& call : calls)
        call.result.set_value({false, {}, "bridge JVM host stopped", {}});
      calls.clear();
      outstanding_paper_pings = 0;
    }
    // Failed start returns only after Java cleanup and DestroyJavaVM finish.
    if (!startup_delivered) {
      if (!teardown_error.empty())
        initialized.error += "; " + teardown_error;
      if (!initialized.ok && initialized.error.empty())
        initialized.error = "bridge JVM initialization failed";
      startup.set_value(std::move(initialized));
    }
  }
#endif
};

JvmHost::JvmHost() : impl_(std::make_unique<Impl>()) {}
JvmHost::~JvmHost() {
  stop();
}

bool JvmHost::supported() {
#if defined(PLUSMC_HAS_JVM) && PLUSMC_HAS_JVM
  return true;
#else
  return false;
#endif
}

bool JvmHost::start(const JvmOptions& options, std::string* error) {
  std::lock_guard lifecycle(impl_->lifecycle);
  {
    std::lock_guard lock(impl_->mutex);
    if (impl_->accepting)
      return deliver({false, {}, "bridge JVM host is already running", {}}, nullptr, error);
  }
  if (impl_->worker.joinable())
    impl_->worker.join();
#if defined(PLUSMC_HAS_JVM) && PLUSMC_HAS_JVM
  {
    std::lock_guard lock(impl_->mutex);
    impl_->stopping = false;
    impl_->paper_requested = false;
    impl_->outstanding_paper_pings = 0;
    impl_->shutdown_error.clear();
  }
  std::promise<Result> startup;
  auto ready = startup.get_future();
  try {
    impl_->worker = std::thread(&Impl::run, impl_.get(), options, std::move(startup));
  } catch (const std::exception& e) {
    return deliver({false, {}, std::string("cannot start bridge JVM thread: ") + e.what(), {}},
                   nullptr, error);
  }
  return deliver(ready.get(), nullptr, error);
#else
  (void)options;
  return deliver(
      {false,
       {},
       "this build has no embedded JVM support; configure with PLUSMC_BRIDGE_JVM=ON and a JDK",
       {}},
      nullptr, error);
#endif
}

bool JvmHost::ping(const std::string& input, std::string* reply, std::string* error) {
  Impl::Call call;
  call.input = input;
  auto ready = call.result.get_future();
  {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->accepting)
      return deliver({false, {}, "bridge JVM host is not running", {}}, reply, error);
    impl_->calls.push_back(std::move(call));
  }
  impl_->wake.notify_one();
  return deliver(ready.get(), reply, error);
}

bool JvmHost::plan_plugins(const std::vector<PluginDescriptor>& plugins,
                           std::vector<PluginStatus>* results, std::string* error) {
  Impl::Call call;
  call.kind = Impl::Call::Kind::Plan;
  call.plugins = plugins;
  auto ready = call.result.get_future();
  {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->accepting)
      return deliver({false, {}, "bridge JVM host is not running", {}}, nullptr, error);
    impl_->calls.push_back(std::move(call));
  }
  impl_->wake.notify_one();
  Result result = ready.get();
  if (results)
    *results = std::move(result.plugins);
  if (error)
    *error = std::move(result.error);
  return result.ok;
}

bool JvmHost::boot_paper(const PaperBootOptions& options, std::string* status, std::string* error) {
  if (options.data_dir.empty()) {
    return deliver({false,
                    {},
                    "Paper data directory is required; refusing to write into the host "
                    "working directory",
                    {}},
                   status, error);
  }
  Impl::Call call;
  call.kind = Impl::Call::Kind::PaperBoot;
  call.paper = options;
  auto ready = call.result.get_future();
  {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->accepting)
      return deliver({false, {}, "bridge JVM host is not running", {}}, status, error);
    if (impl_->paper_requested)
      return deliver({false, {}, "Paper was already booted in this JVM; restart the process", {}},
                     status, error);
    impl_->paper_requested = true;
    impl_->calls.push_back(std::move(call));
  }
  impl_->wake.notify_one();
  return deliver(ready.get(), status, error);
}

bool JvmHost::paper_ping(const std::string& motd, int online, int max, int protocol,
                         const std::string& version, std::chrono::milliseconds timeout,
                         std::size_t max_outstanding, std::string* motd_out, std::string* error) {
  if (max_outstanding < 1)
    max_outstanding = 1;
  Impl::Call call;
  call.kind = Impl::Call::Kind::PaperPing;
  call.motd = motd;
  call.online = online;
  call.max = max;
  call.protocol = protocol;
  call.version = version;
  auto ready = call.result.get_future();
  {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->accepting)
      return deliver({false, {}, "bridge JVM host is not running", {}}, motd_out, error);
    if (impl_->outstanding_paper_pings >= max_outstanding) {
      // The worker cannot abandon a queued ping, so refuse new ones instead of
      // growing the queue. The caller answers with its base MOTD.
      return deliver(
          {false,
           {},
           "bridge Paper ping queue is full: " + std::to_string(impl_->outstanding_paper_pings) +
               " outstanding (cap " + std::to_string(max_outstanding) + ")",
           {}},
          motd_out, error);
    }
    // Count only after the queue owns the call: a failed push must not leave
    // a slot with no call for the worker to release.
    impl_->calls.push_back(std::move(call));
    ++impl_->outstanding_paper_pings;
  }
  impl_->wake.notify_one();
  if (ready.wait_for(timeout) != std::future_status::ready) {
    // Stop waiting, but do not cancel: the worker owns the queued promise and
    // resolves it when the event finishes. The caller only loses the answer.
    return deliver({false,
                    {},
                    "bridge Paper ping timed out after " + std::to_string(timeout.count()) + " ms",
                    {}},
                   motd_out, error);
  }
  return deliver(ready.get(), motd_out, error);
}

bool JvmHost::paper_join(const std::string& name, const std::string& uuid,
                         std::chrono::milliseconds timeout, std::string* status,
                         std::string* error) {
  Impl::Call call;
  call.kind = Impl::Call::Kind::PaperJoin;
  call.name = name;
  call.uuid = uuid;
  auto ready = call.result.get_future();
  {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->accepting)
      return deliver({false, {}, "bridge JVM host is not running", {}}, status, error);
    impl_->calls.push_back(std::move(call));
  }
  impl_->wake.notify_one();
  if (ready.wait_for(timeout) != std::future_status::ready) {
    // Stop waiting, but do not cancel: the worker owns the queued promise and
    // fires the event when the server thread runs it. The caller only loses
    // the answer.
    return deliver({false,
                    {},
                    "bridge Paper join timed out after " + std::to_string(timeout.count()) + " ms",
                    {}},
                   status, error);
  }
  return deliver(ready.get(), status, error);
}

bool JvmHost::paper_leave(const std::string& name, const std::string& uuid,
                          std::chrono::milliseconds timeout, std::string* status,
                          std::string* error) {
  Impl::Call call;
  call.kind = Impl::Call::Kind::PaperLeave;
  call.name = name;
  call.uuid = uuid;
  auto ready = call.result.get_future();
  {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->accepting)
      return deliver({false, {}, "bridge JVM host is not running", {}}, status, error);
    impl_->calls.push_back(std::move(call));
  }
  impl_->wake.notify_one();
  if (ready.wait_for(timeout) != std::future_status::ready) {
    // Stop waiting, but do not cancel: the worker owns the queued promise and
    // fires the quit when the server thread runs it. The caller only loses the
    // answer.
    return deliver({false,
                    {},
                    "bridge Paper quit timed out after " + std::to_string(timeout.count()) + " ms",
                    {}},
                   status, error);
  }
  return deliver(ready.get(), status, error);
}

bool JvmHost::paper_command(const std::string& name, const std::string& uuid,
                            const std::string& line, std::chrono::milliseconds timeout,
                            PaperCommandReply* reply, std::string* error) {
  if (!reply) {
    if (error)
      *error = "Paper command reply output is required";
    return false;
  }
  Impl::Call call;
  call.kind = Impl::Call::Kind::PaperCommand;
  call.name = name;
  call.uuid = uuid;
  call.command = line;
  auto ready = call.result.get_future();
  {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->accepting)
      return deliver({false, {}, "bridge JVM host is not running", {}}, nullptr, error);
    impl_->calls.push_back(std::move(call));
  }
  impl_->wake.notify_one();
  if (ready.wait_for(timeout) != std::future_status::ready) {
    // Stop waiting, but do not cancel: the worker owns the queued promise and
    // runs the command when Paper's server thread takes it. The caller only
    // loses the answer.
    return deliver(
        {false,
         {},
         "bridge Paper command timed out after " + std::to_string(timeout.count()) + " ms",
         {}},
        nullptr, error);
  }
  Result result = ready.get();
  if (!result.ok) {
    if (error)
      *error = std::move(result.error);
    return false;
  }
  reply->handled = result.handled;
  reply->output = std::move(result.output);
  if (error)
    error->clear();
  return true;
}

bool JvmHost::paper_commands(std::chrono::milliseconds timeout, std::vector<std::string>* names,
                             std::string* error) {
  if (!names) {
    if (error)
      *error = "Paper command list output is required";
    return false;
  }
  Impl::Call call;
  call.kind = Impl::Call::Kind::PaperCommands;
  auto ready = call.result.get_future();
  {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->accepting) {
      if (error)
        *error = "bridge JVM host is not running";
      return false;
    }
    impl_->calls.push_back(std::move(call));
  }
  impl_->wake.notify_one();
  if (ready.wait_for(timeout) != std::future_status::ready) {
    if (error)
      *error =
          "bridge Paper command list timed out after " + std::to_string(timeout.count()) + " ms";
    return false;
  }
  Result result = ready.get();
  if (!result.ok) {
    if (error)
      *error = std::move(result.error);
    return false;
  }
  *names = std::move(result.rows);
  if (error)
    error->clear();
  return true;
}

bool JvmHost::paper_suggest(const std::string& name, const std::string& uuid,
                            const std::string& line, std::chrono::milliseconds timeout,
                            std::vector<std::string>* suggestions, std::string* error) {
  if (!suggestions) {
    if (error)
      *error = "Paper suggestion output is required";
    return false;
  }
  Impl::Call call;
  call.kind = Impl::Call::Kind::PaperSuggest;
  call.name = name;
  call.uuid = uuid;
  call.command = line;
  auto ready = call.result.get_future();
  {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->accepting) {
      if (error)
        *error = "bridge JVM host is not running";
      return false;
    }
    impl_->calls.push_back(std::move(call));
  }
  impl_->wake.notify_one();
  if (ready.wait_for(timeout) != std::future_status::ready) {
    if (error)
      *error = "bridge Paper suggestion timed out after " + std::to_string(timeout.count()) + " ms";
    return false;
  }
  Result result = ready.get();
  if (!result.ok) {
    if (error)
      *error = std::move(result.error);
    return false;
  }
  *suggestions = std::move(result.rows);
  if (error)
    error->clear();
  return true;
}

bool JvmHost::stop_paper(std::string* status, std::string* error) {
  Impl::Call call;
  call.kind = Impl::Call::Kind::PaperStop;
  auto ready = call.result.get_future();
  {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->accepting)
      return deliver({false, {}, "bridge JVM host is not running", {}}, status, error);
    impl_->calls.push_back(std::move(call));
  }
  impl_->wake.notify_one();
  return deliver(ready.get(), status, error);
}

void JvmHost::stop() {
  stop(nullptr);
}

bool JvmHost::stop(std::string* error) {
  std::lock_guard lifecycle(impl_->lifecycle);
  {
    std::lock_guard lock(impl_->mutex);
    impl_->accepting = false;
    impl_->stopping = true;
  }
  impl_->wake.notify_one();
  if (impl_->worker.joinable())
    impl_->worker.join();
  std::lock_guard lock(impl_->mutex);
  if (error)
    *error = impl_->shutdown_error;
  return impl_->shutdown_error.empty();
}

bool JvmHost::running() const {
  std::lock_guard lock(impl_->mutex);
  return impl_->accepting;
}

} // namespace mc::bridge

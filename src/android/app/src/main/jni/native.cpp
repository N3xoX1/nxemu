#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <jni.h>
#include <malloc.h>
#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include <common/json.h>
#include <nxemu-core/app_init.h>
#include <nxemu-core/settings/identifiers.h>
#include <nxemu-core/settings/settings.h>
#include <nxemu-core/version.h>
#include <yuzu_common/android/java_bridge.h>
#include <yuzu_common/fs/fs_android.h>
#include <yuzu_common/fs/path_util.h>
#include "emulation_session.h"
#include "notification.h"
#include "settings/settings_bridge.h"
#include "settings/ui_settings.h"

namespace
{
    constexpr const char * kLogTag = "NxEmu";

    std::string JStringToUtf8(JNIEnv * env, jstring value)
    {
        if (value == nullptr)
        {
            return {};
        }
        const char * chars = env->GetStringUTFChars(value, nullptr);
        std::string result = chars != nullptr ? chars : "";
        if (chars != nullptr)
        {
            env->ReleaseStringUTFChars(value, chars);
        }
        return result;
    }

    class FirmwareInstallListener final : public IFirmwareInstallObserver
    {
    public:
        FirmwareInstallListener(JNIEnv * env, jobject listener) :
            m_env(env),
            m_listener(listener)
        {
            jclass clazz = env->GetObjectClass(listener);
            m_onProgress = env->GetMethodID(clazz, "onProgress", "(IJJ)Z");
            m_confirmReplace = env->GetMethodID(clazz, "confirmReplace", "(Ljava/lang/String;Ljava/lang/String;)Z");
            env->DeleteLocalRef(clazz);
        }

        bool FirmwareInstallProgress(FirmwareInstallStage stage, uint64_t done, uint64_t total) override
        {
            const jboolean result = m_env->CallBooleanMethod(m_listener, m_onProgress, static_cast<jint>(stage), static_cast<jlong>(done), static_cast<jlong>(total));
            return !ClearException() && result == JNI_TRUE;
        }

        bool ConfirmFirmwareReplacement(const char * packageVersion, const char * installedVersion) override
        {
            jstring package = m_env->NewStringUTF(packageVersion);
            jstring installed = m_env->NewStringUTF(installedVersion);
            const jboolean result = m_env->CallBooleanMethod(m_listener, m_confirmReplace, package, installed);
            m_env->DeleteLocalRef(package);
            m_env->DeleteLocalRef(installed);
            return !ClearException() && result == JNI_TRUE;
        }

    private:
        bool ClearException()
        {
            if (!m_env->ExceptionCheck())
            {
                return false;
            }
            m_env->ExceptionDescribe();
            m_env->ExceptionClear();
            return true;
        }

        JNIEnv * const m_env;
        const jobject m_listener;
        jmethodID m_onProgress = nullptr;
        jmethodID m_confirmReplace = nullptr;
    };

    std::string FailJson(const std::string & path, const char * err)
    {
        JsonValue obj(JsonValueType::Object);
        obj["path"] = path;
        obj["title"] = "";
        obj["programId"] = "0";
        obj["fileType"] = 0;
        obj["icon"] = "";
        obj["error"] = err != nullptr ? err : "";
        return JsonStyledWriter().write(obj);
    }
}

extern "C" JNIEXPORT void JNICALL
Java_org_nxemu_NativeLibrary_appInit(JNIEnv * env, jclass /*clazz*/, jstring appDirectory,
                                     jstring nativeModuleLibDir)
{
    JavaVM * vm = nullptr;
    env->GetJavaVM(&vm);
    SetJavaVM(vm);

    jclass local_class = env->FindClass("org/nxemu/NativeLibrary");
    SetNativeLibraryGlobalRef(env->NewGlobalRef(local_class));
    env->DeleteLocalRef(local_class);

    const std::string baseDir = JStringToUtf8(env, appDirectory);
    const std::string moduleDir = JStringToUtf8(env, nativeModuleLibDir);
    Common::FS::SetAppDirectory(std::string(baseDir));

    __android_log_print(ANDROID_LOG_INFO, kLogTag, "_____     _____            ");
    __android_log_print(ANDROID_LOG_INFO, kLogTag, "|   | |_ _|   __|_____ _ _ ");
    __android_log_print(ANDROID_LOG_INFO, kLogTag, "| | | |_'_|   __|     | | |");
    __android_log_print(ANDROID_LOG_INFO, kLogTag, "|_|___|_,_|_____|_|_|_|___|");
    __android_log_print(ANDROID_LOG_INFO, kLogTag, "");
    __android_log_print(ANDROID_LOG_INFO, kLogTag, "https://www.nxemu.com/");
    __android_log_print(ANDROID_LOG_INFO, kLogTag, "%s Version %s", VER_FILE_DESCRIPTION_STR, VER_FILE_VERSION_STR);
    __android_log_print(ANDROID_LOG_INFO, kLogTag, "baseDir: %s", baseDir.c_str());
    __android_log_print(ANDROID_LOG_INFO, kLogTag, "moduleDir: %s", moduleDir.c_str());

    SetNotification(&AndroidNotification::GetInstance());
    if (!AppInit(moduleDir.c_str(), baseDir.c_str()))
    {
        __android_log_print(ANDROID_LOG_ERROR, kLogTag, "AppInit failed (app=%s module=%s)", baseDir.c_str(), moduleDir.c_str());
        return;
    }
    SetupUISetting();

    SettingsStore & store = SettingsStore::GetInstance();
    store.SetString(NXCoreSetting::ModuleDirectory, moduleDir.c_str());
    SettingsChange_Start(vm, env);
    EmulationSession::GetInstance().InitializeSystem();
}

extern "C" JNIEXPORT void JNICALL
Java_org_nxemu_NativeLibrary_appCleanup(JNIEnv * env, jclass /*clazz*/)
{
    EmulationSession::GetInstance().ShutdownSystem();
    SettingsChange_Stop(env);
    AppCleanup();
    Common::FS::Android::UnRegisterCallbacks(env);
    ClearNativeLibraryGlobalRef(env);
}

extern "C" JNIEXPORT jstring JNICALL
Java_org_nxemu_NativeLibrary_queryRomMetadata(JNIEnv * env, jclass /*clazz*/, jstring j_path)
{
    if (j_path == nullptr)
    {
        const std::string json = FailJson({}, "null_path");
        return env->NewStringUTF(json.c_str());
    }

    const std::string path = JStringToUtf8(env, j_path);
    const std::string json = EmulationSession::GetInstance().QueryRomMetadata(path);
    if (json.empty())
    {
        const std::string fail = FailJson(path, "metadata_unavailable");
        return env->NewStringUTF(fail.c_str());
    }
    return env->NewStringUTF(json.c_str());
}

extern "C" JNIEXPORT jstring JNICALL
Java_org_nxemu_NativeLibrary_queryRomInfo(JNIEnv * env, jclass /*clazz*/, jstring j_path, jlong program_id)
{
    const std::string path = JStringToUtf8(env, j_path);
    const std::string json = EmulationSession::GetInstance().QueryRomInfo(path, static_cast<uint64_t>(program_id));
    if (json.empty())
    {
        return env->NewStringUTF("{}");
    }
    return env->NewStringUTF(json.c_str());
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_nxemu_NativeLibrary_canOpenRom(JNIEnv * env, jclass /*clazz*/, jstring j_path, jlong program_id)
{
    if (j_path == nullptr)
    {
        return JNI_FALSE;
    }
    const std::string path = JStringToUtf8(env, j_path);
    return EmulationSession::GetInstance().CanOpenRom(path, static_cast<uint64_t>(program_id)) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_nxemu_NativeLibrary_emulationSurfaceReady(JNIEnv * env, jclass /*clazz*/, jobject jsurface,
                                                   jfloat pixel_ratio, jstring jpath, jlong program_id)
{
    if (jsurface == nullptr || jpath == nullptr)
    {
        __android_log_print(ANDROID_LOG_ERROR, kLogTag, "emulationSurfaceReady: null surface or path");
        return JNI_FALSE;
    }

    ANativeWindow * nw = ANativeWindow_fromSurface(env, jsurface);
    if (nw == nullptr)
    {
        __android_log_print(ANDROID_LOG_ERROR, kLogTag, "emulationSurfaceReady: ANativeWindow_fromSurface failed");
        return JNI_FALSE;
    }

    const std::string rom_path = JStringToUtf8(env, jpath);
    if (rom_path.empty())
    {
        ANativeWindow_release(nw);
        __android_log_print(ANDROID_LOG_ERROR, kLogTag, "emulationSurfaceReady: empty path");
        return JNI_FALSE;
    }

    return EmulationSession::GetInstance().Run(nw, pixel_ratio, rom_path, static_cast<uint64_t>(program_id)) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jint JNICALL
Java_org_nxemu_NativeLibrary_processProgramEvents(JNIEnv * /*env*/, jclass /*clazz*/)
{
    return static_cast<jint>(EmulationSession::GetInstance().ProcessProgramEvents());
}

extern "C" JNIEXPORT void JNICALL
Java_org_nxemu_NativeLibrary_emulationSurfaceDestroyed(JNIEnv * /*env*/, jclass /*clazz*/)
{
    EmulationSession::GetInstance().SurfaceDestroyed();
}

extern "C" JNIEXPORT void JNICALL
Java_org_nxemu_NativeLibrary_trimMemory(JNIEnv * /*env*/, jclass /*clazz*/, jint level)
{
    // ComponentCallbacks2: TRIM_MEMORY_RUNNING_CRITICAL (15), or the app in the background (40 and
    // above). Not TRIM_MEMORY_UI_HIDDEN (20): it comes each time the player looks at another app.
    if (level == 15 || level >= 40)
    {
        EmulationSession::GetInstance().TrimMemory();
    }
    // TRIM_MEMORY_RUNNING_LOW (10) and above, or the app in the background. Bionic keeps freed heap
    // pages (shader/pipeline evictions, boot builds) resident until a purge; this is Android's
    // malloc_trim (Lichii #1271 on Linux).
    if (level < 10)
    {
        return;
    }
#if defined(M_PURGE_ALL)
    const int purged = mallopt(M_PURGE_ALL, 0);
#elif defined(M_PURGE)
    const int purged = mallopt(M_PURGE, 0);
#else
    const int purged = 0;
#endif
    __android_log_print(ANDROID_LOG_INFO, kLogTag, "onTrimMemory(%d): native heap purge %s", level,
                        purged == 1 ? "done" : "unsupported");
}

extern "C" JNIEXPORT void JNICALL
Java_org_nxemu_NativeLibrary_emulationStopped(JNIEnv * /*env*/, jclass /*clazz*/)
{
    EmulationSession::GetInstance().Stop();
}

extern "C" JNIEXPORT void JNICALL
Java_org_nxemu_NativeLibrary_surfaceChanged(JNIEnv * env, jclass /*clazz*/, jobject jsurface)
{
    if (jsurface == nullptr)
    {
        return;
    }
    ANativeWindow * nw = ANativeWindow_fromSurface(env, jsurface);
    if (nw == nullptr)
    {
        __android_log_print(ANDROID_LOG_ERROR, kLogTag, "surfaceChanged: ANativeWindow_fromSurface failed");
        return;
    }
    EmulationSession & session = EmulationSession::GetInstance();
    session.SetNativeWindow(nw);
    session.SurfaceChanged();
}

extern "C" JNIEXPORT jdoubleArray JNICALL
Java_org_nxemu_NativeLibrary_getPerfStats(JNIEnv * env, jclass /*clazz*/)
{
    jdoubleArray j_stats = env->NewDoubleArray(4);
    const std::array<double, 4> results = EmulationSession::GetInstance().GetPerfStats();
    env->SetDoubleArrayRegion(j_stats, 0, 4, results.data());
    return j_stats;
}

extern "C" JNIEXPORT jint JNICALL
Java_org_nxemu_NativeLibrary_getShadersBuilding(JNIEnv * /*env*/, jclass /*clazz*/)
{
    return static_cast<jint>(EmulationSession::GetInstance().GetShadersBuilding());
}

extern "C" JNIEXPORT jstring JNICALL
Java_org_nxemu_NativeLibrary_getFirmwareVersion(JNIEnv * env, jclass /*clazz*/)
{
    const std::string version = EmulationSession::GetInstance().GetFirmwareVersion();
    return env->NewStringUTF(version.c_str());
}

extern "C" JNIEXPORT jstring JNICALL
Java_org_nxemu_NativeLibrary_getGameCardFirmwareUpdate(JNIEnv * env, jclass /*clazz*/, jstring j_path)
{
    const std::string version = EmulationSession::GetInstance().GetGameCardFirmwareUpdate(JStringToUtf8(env, j_path));
    return env->NewStringUTF(version.c_str());
}

extern "C" JNIEXPORT jint JNICALL
Java_org_nxemu_NativeLibrary_installFirmware(JNIEnv * env, jclass /*clazz*/, jstring j_path, jobject j_listener)
{
    const std::string path = JStringToUtf8(env, j_path);
    if (path.empty() || j_listener == nullptr)
    {
        return static_cast<jint>(FirmwareInstallStatus::SourceUnreadable);
    }
    FirmwareInstallListener listener(env, j_listener);
    return static_cast<jint>(EmulationSession::GetInstance().InstallFirmware(path, listener));
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_nxemu_NativeLibrary_exportSaveData(JNIEnv * env, jclass /*clazz*/, jstring j_directory, jstring j_zip)
{
    return EmulationSession::GetInstance().ExportSaveData(JStringToUtf8(env, j_directory), JStringToUtf8(env, j_zip)) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jstring JNICALL
Java_org_nxemu_NativeLibrary_getAppVersion(JNIEnv * env, jclass /*clazz*/)
{
    return env->NewStringUTF(VER_FILE_VERSION_STR);
}

extern "C" JNIEXPORT void JNICALL
Java_org_nxemu_NativeLibrary_pauseEmulation(JNIEnv * /*env*/, jclass /*clazz*/)
{
    EmulationSession::GetInstance().SetPaused(true);
}

extern "C" JNIEXPORT void JNICALL
Java_org_nxemu_NativeLibrary_unpauseEmulation(JNIEnv * /*env*/, jclass /*clazz*/)
{
    EmulationSession::GetInstance().SetPaused(false);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_nxemu_NativeLibrary_isPaused(JNIEnv * /*env*/, jclass /*clazz*/)
{
    return EmulationSession::GetInstance().IsPaused() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jlongArray JNICALL
Java_org_nxemu_NativeLibrary_getSaveStates(JNIEnv * env, jclass /*clazz*/)
{
    const std::vector<int64_t> times = EmulationSession::GetInstance().SaveStateTimes();
    const jsize count = static_cast<jsize>(times.size());
    jlongArray result = env->NewLongArray(count);
    if (result != nullptr)
    {
        env->SetLongArrayRegion(result, 0, count, reinterpret_cast<const jlong *>(times.data()));
    }
    return result;
}

extern "C" JNIEXPORT jstring JNICALL
Java_org_nxemu_NativeLibrary_saveState(JNIEnv * env, jclass /*clazz*/)
{
    return env->NewStringUTF(EmulationSession::GetInstance().SaveState().c_str());
}

extern "C" JNIEXPORT jstring JNICALL
Java_org_nxemu_NativeLibrary_loadState(JNIEnv * env, jclass /*clazz*/, jlong time)
{
    return env->NewStringUTF(EmulationSession::GetInstance().LoadState(time).c_str());
}

extern "C" JNIEXPORT jbyteArray JNICALL
Java_org_nxemu_NativeLibrary_getAppletCaptureBuffer(JNIEnv * env, jclass /*clazz*/)
{
    std::vector<uint8_t> bytes;
    uint32_t width = 0;
    uint32_t height = 0;
    if (!EmulationSession::GetInstance().ReadAppletCapture(bytes, width, height) || bytes.empty())
    {
        return env->NewByteArray(0);
    }
    jbyteArray buffer = env->NewByteArray(static_cast<jsize>(bytes.size()));
    if (buffer == nullptr)
    {
        return env->NewByteArray(0);
    }
    env->SetByteArrayRegion(buffer, 0, static_cast<jsize>(bytes.size()), reinterpret_cast<const jbyte *>(bytes.data()));
    return buffer;
}

extern "C" JNIEXPORT jint JNICALL
Java_org_nxemu_NativeLibrary_getAppletCaptureWidth(JNIEnv * /*env*/, jclass /*clazz*/)
{
    uint32_t width = 0;
    uint32_t height = 0;
    EmulationSession::GetInstance().AppletCaptureSize(width, height);
    return static_cast<jint>(width);
}

extern "C" JNIEXPORT jint JNICALL
Java_org_nxemu_NativeLibrary_getAppletCaptureHeight(JNIEnv * /*env*/, jclass /*clazz*/)
{
    uint32_t width = 0;
    uint32_t height = 0;
    EmulationSession::GetInstance().AppletCaptureSize(width, height);
    return static_cast<jint>(height);
}

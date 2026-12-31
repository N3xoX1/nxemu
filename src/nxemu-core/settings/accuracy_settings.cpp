#include "accuracy_settings.h"
#include "identifiers.h"
#include "settings.h"
#include <common/json.h>
#include <iterator>
#include <optional>

namespace
{
constexpr const char * AccuracySection = "accuracy";
constexpr int32_t FollowsAutomatic = -1;
constexpr const char * GpuAccuracyNames[] = {"Normal", "High", "Extreme", "Automatic", "Custom"};

struct ChoiceSetting
{
    const char * system;
    const char * game;
    const char * key;
    int32_t defaultValue;
    int32_t valueCount;
    const char * const * names;
    bool debugSetting;
};

constexpr ChoiceSetting level_setting = {NXCoreSetting::SystemGpuAccuracy, NXCoreSetting::GameGpuAccuracy, "gpu", static_cast<int32_t>(GpuAccuracy::Automatic), static_cast<int32_t>(std::size(GpuAccuracyNames)), GpuAccuracyNames, false};
constexpr ChoiceSetting memory_reads_setting = {NXCoreSetting::SystemDmaAccuracy, NXCoreSetting::GameDmaAccuracy, "dma_accuracy", static_cast<int32_t>(DmaAccuracy::Default), static_cast<int32_t>(DmaAccuracy::Safe) + 1, nullptr, true};
constexpr const ChoiceSetting * choice_settings[] = {&level_setting, &memory_reads_setting};

struct GpuFeatureKey
{
    GpuAccuracyFeature feature;
    const char * name;
    const char * runtime;
    const char * systemCustom;
    const char * gameCustom;
};

constexpr GpuFeatureKey gpu_feature_keys[] = {
    {GpuAccuracyFeature::CheckModifiedTextures, "check_modified_textures", NXCoreSetting::GpuCheckModifiedTextures, NXCoreSetting::SystemGpuCustomCheckModifiedTextures, NXCoreSetting::GameGpuCustomCheckModifiedTextures},
    {GpuAccuracyFeature::WaitForAsyncFlush, "wait_for_async_flush", NXCoreSetting::GpuWaitForAsyncFlush, NXCoreSetting::SystemGpuCustomWaitForAsyncFlush, NXCoreSetting::GameGpuCustomWaitForAsyncFlush},
    {GpuAccuracyFeature::PreciseOcclusionQueries, "precise_occlusion_queries", NXCoreSetting::GpuPreciseOcclusionQueries, NXCoreSetting::SystemGpuCustomPreciseOcclusionQueries, NXCoreSetting::GameGpuCustomPreciseOcclusionQueries},
    {GpuAccuracyFeature::AccurateConditionalRendering, "accurate_conditional_rendering", NXCoreSetting::GpuAccurateConditionalRendering, NXCoreSetting::SystemGpuCustomAccurateConditionalRendering, NXCoreSetting::GameGpuCustomAccurateConditionalRendering},
    {GpuAccuracyFeature::ResumeQueryCounters, "resume_query_counters", NXCoreSetting::GpuResumeQueryCounters, NXCoreSetting::SystemGpuCustomResumeQueryCounters, NXCoreSetting::GameGpuCustomResumeQueryCounters},
    {GpuAccuracyFeature::UseCalculatedIndexBounds, "use_calculated_index_bounds", NXCoreSetting::GpuUseCalculatedIndexBounds, NXCoreSetting::SystemGpuCustomUseCalculatedIndexBounds, NXCoreSetting::GameGpuCustomUseCalculatedIndexBounds},
    {GpuAccuracyFeature::SafeDmaReads, "safe_dma_reads", NXCoreSetting::GpuSafeDmaReads, NXCoreSetting::SystemGpuCustomSafeDmaReads, NXCoreSetting::GameGpuCustomSafeDmaReads},
    {GpuAccuracyFeature::ExactReadback, "exact_readback", NXCoreSetting::GpuExactReadback, NXCoreSetting::SystemGpuCustomExactReadback, NXCoreSetting::GameGpuCustomExactReadback},
    {GpuAccuracyFeature::FencesWaitForGpuThread, "fences_wait_for_gpu_thread", NXCoreSetting::GpuFencesWaitForGpuThread, NXCoreSetting::SystemGpuCustomFencesWaitForGpuThread, NXCoreSetting::GameGpuCustomFencesWaitForGpuThread},
    {GpuAccuracyFeature::PatchesWaitForGpuFences, "patches_wait_for_gpu_fences", NXCoreSetting::GpuPatchesWaitForGpuFences, NXCoreSetting::SystemGpuCustomPatchesWaitForGpuFences, NXCoreSetting::GameGpuCustomPatchesWaitForGpuFences},
    {GpuAccuracyFeature::PayloadsWaitForOcclusionReports, "payloads_wait_for_occlusion_reports", NXCoreSetting::GpuPayloadsWaitForOcclusionReports, NXCoreSetting::SystemGpuCustomPayloadsWaitForOcclusionReports, NXCoreSetting::GameGpuCustomPayloadsWaitForOcclusionReports},
};

GpuAccuracyOverrides title_accuracy;
bool loading_game = false;

SettingsStore & Store()
{
    return SettingsStore::GetInstance();
}

JsonValue Member(const JsonValue & section, const char * key)
{
    return section.isObject() ? section[key] : JsonValue();
}

bool IsValidChoice(const ChoiceSetting & setting, int32_t value)
{
    return value >= 0 && value < setting.valueCount;
}

std::optional<int32_t> ChoiceFromJson(const ChoiceSetting & setting, const JsonValue & value)
{
    std::optional<int32_t> result;
    if (setting.names != nullptr && value.isString())
    {
        for (int32_t index = 0; index < setting.valueCount; index++)
        {
            if (value.asString() == setting.names[index])
            {
                result = index;
            }
        }
    }
    else if (setting.names == nullptr && value.isInt() && value.asInt64() >= 0 && value.asInt64() < setting.valueCount)
    {
        result = static_cast<int32_t>(value.asInt64());
    }
    return result;
}

JsonValue ChoiceToJson(const ChoiceSetting & setting, int32_t value)
{
    return setting.names != nullptr ? JsonValue(setting.names[value]) : JsonValue(value);
}

void LoadChoices(const JsonValue & saved, bool game)
{
    for (const ChoiceSetting * setting : choice_settings)
    {
        const std::optional<int32_t> value = ChoiceFromJson(*setting, Member(saved, setting->key));
        Store().SetInt(game ? setting->game : setting->system, value.value_or(game ? UseSystemSetting : setting->defaultValue));
    }
    const JsonValue custom = Member(saved, "custom");
    for (const GpuFeatureKey & key : gpu_feature_keys)
    {
        const JsonValue value = Member(custom, key.name);
        Store().SetInt(game ? key.gameCustom : key.systemCustom, value.isBool() ? static_cast<int32_t>(value.asBool()) : FollowsAutomatic);
    }
}

JsonValue ChoicesToSave(const JsonValue & saved, bool game)
{
    const bool debugEnabled = Store().DebugSettingsEnabled();
    JsonValue result;
    for (const ChoiceSetting * setting : choice_settings)
    {
        if (setting->debugSetting && !debugEnabled)
        {
            if (!Member(saved, setting->key).isNull())
            {
                result[setting->key] = saved[setting->key];
            }
            continue;
        }
        const int32_t value = Store().GetStoredInt(game ? setting->game : setting->system);
        if (IsValidChoice(*setting, value) && (game || value != setting->defaultValue))
        {
            result[setting->key] = ChoiceToJson(*setting, value);
        }
    }
    if (!debugEnabled)
    {
        if (!Member(saved, "custom").isNull())
        {
            result["custom"] = saved["custom"];
        }
        return result;
    }
    for (const GpuFeatureKey & key : gpu_feature_keys)
    {
        const int32_t value = Store().GetStoredInt(game ? key.gameCustom : key.systemCustom);
        if (value != FollowsAutomatic)
        {
            result["custom"][key.name] = value != 0;
        }
    }
    return result;
}

int32_t ChosenValue(const ChoiceSetting & setting, bool forGame)
{
    const int32_t game = forGame ? Store().GetInt(setting.game) : UseSystemSetting;
    const int32_t value = game != UseSystemSetting ? game : Store().GetInt(setting.system);
    return IsValidChoice(setting, value) ? value : setting.defaultValue;
}

GpuAccuracyOverrides CustomChanges(bool fromGame)
{
    GpuAccuracyOverrides changes;
    for (const GpuFeatureKey & key : gpu_feature_keys)
    {
        const int32_t value = Store().GetInt(fromGame ? key.gameCustom : key.systemCustom);
        if (value != FollowsAutomatic)
        {
            changes.Set(key.feature, value != 0);
        }
    }
    return changes;
}

uint32_t AutomaticGpuFeatures(bool forGame)
{
    return forGame ? title_accuracy.Apply(PresetGpuFeatures(PlatformGpuPreset)) : PresetGpuFeatures(PlatformGpuPreset);
}

const GpuFeatureKey * FindFeatureKey(GpuAccuracyFeature feature)
{
    for (const GpuFeatureKey & key : gpu_feature_keys)
    {
        if (key.feature == feature)
        {
            return &key;
        }
    }
    return nullptr;
}

void ApplyTitleOverrides(const JsonValue & options, GpuAccuracyOverrides & result)
{
    if (!options.isObject())
    {
        return;
    }
    for (const GpuFeatureKey & key : gpu_feature_keys)
    {
        if (options[key.name].isBool())
        {
            result.Set(key.feature, options[key.name].asBool());
        }
    }
    const JsonValue & dma = options["dma_accuracy"];
    if (dma.isInt() && dma.asInt64() >= 0 && dma.asInt64() <= static_cast<int64_t>(DmaAccuracy::Safe))
    {
        result.SetDmaMode(static_cast<DmaAccuracy>(dma.asInt64()));
    }
}

void LoadTitleAccuracy()
{
    title_accuracy = {};
    ApplyTitleOverrides(Store().GetGameDefaults(AccuracySection), title_accuracy);
    // --set accuracy.trial.<feature>=<value> overlays the title's settings for this run.
    ApplyTitleOverrides(Member(Store().GetSettings(AccuracySection), "trial"), title_accuracy);
}

void PublishGpuBehaviors()
{
    SettingsStore & store = Store();
    const uint32_t flags = ResolvedGpuFeatures(true);
    for (const GpuFeatureKey & key : gpu_feature_keys)
    {
        store.SetBool(key.runtime, HasGpuFeature(flags, key.feature));
    }
    const DmaAccuracy dma = HasGpuFeature(flags, GpuAccuracyFeature::ForcedDmaSafe)     ? DmaAccuracy::Safe
                            : HasGpuFeature(flags, GpuAccuracyFeature::ForcedDmaUnsafe) ? DmaAccuracy::Unsafe
                                                                                        : DmaAccuracy::Default;
    store.SetInt(NXCoreSetting::GpuDmaAccuracy, static_cast<int32_t>(dma));
}

void AccuracySettingChanged(const char * /*setting*/, void * /*userData*/)
{
    if (!loading_game)
    {
        PublishGpuBehaviors();
    }
}

void GameTitleChanged(const char * /*setting*/, void * /*userData*/)
{
    loading_game = true;
    LoadTitleAccuracy();
    LoadChoices(Store().GetGameSettings(AccuracySection), true);
    loading_game = false;
    PublishGpuBehaviors();
}
} // namespace

void SetupAccuracySettings(void)
{
    SettingsStore & store = Store();
    for (const ChoiceSetting * setting : choice_settings)
    {
        store.SetDefaultInt(setting->system, setting->defaultValue);
        store.SetDefaultInt(setting->game, UseSystemSetting);
        store.SetDebugSetting(setting->system, setting->debugSetting);
        store.SetDebugSetting(setting->game, setting->debugSetting);
    }
    for (const GpuFeatureKey & key : gpu_feature_keys)
    {
        for (const char * id : {key.systemCustom, key.gameCustom})
        {
            store.SetDefaultInt(id, FollowsAutomatic);
            store.SetDebugSetting(id, true);
        }
    }
    LoadChoices(store.GetSettings(AccuracySection), false);
    GameTitleChanged(NXCoreSetting::GameTitleId, nullptr);
    for (const ChoiceSetting * setting : choice_settings)
    {
        store.RegisterCallback(setting->system, AccuracySettingChanged, nullptr);
        store.RegisterCallback(setting->game, AccuracySettingChanged, nullptr);
    }
    for (const GpuFeatureKey & key : gpu_feature_keys)
    {
        store.RegisterCallback(key.systemCustom, AccuracySettingChanged, nullptr);
        store.RegisterCallback(key.gameCustom, AccuracySettingChanged, nullptr);
    }
    store.RegisterCallback(NXCoreSetting::DebugSettingsEnabled, AccuracySettingChanged, nullptr);
    store.RegisterCallback(NXCoreSetting::GameTitleId, GameTitleChanged, nullptr);
}

void SaveAccuracySettings(void)
{
    SettingsStore & store = Store();
    JsonValue system = ChoicesToSave(store.GetSettings(AccuracySection), false);
    JsonValue game = ChoicesToSave(store.GetGameSettings(AccuracySection), true);
    store.SetSettings(AccuracySection, system);
    store.SetGameSettings(AccuracySection, game);
}

GpuAccuracy EffectiveGpuAccuracy(bool forGame)
{
    const GpuAccuracy level = static_cast<GpuAccuracy>(ChosenValue(level_setting, forGame));
    return level == GpuAccuracy::Custom && !Store().DebugSettingsEnabled() ? GpuAccuracy::Automatic : level;
}

uint32_t ResolvedGpuFeatures(bool forGame)
{
    const GpuAccuracy level = EffectiveGpuAccuracy(forGame);
    const DmaAccuracy memoryReads = static_cast<DmaAccuracy>(ChosenValue(memory_reads_setting, forGame));
    if (!forGame)
    {
        return ResolveGpuFeatures(level, GpuAccuracyOverrides{}, CustomChanges(false), memoryReads);
    }
    const bool gameCustom = Store().GetInt(NXCoreSetting::GameGpuAccuracy) == static_cast<int32_t>(GpuAccuracy::Custom);
    return ResolveGpuFeatures(level, title_accuracy, CustomChanges(gameCustom), memoryReads);
}

bool IsGpuReadbackExact(bool forGame)
{
    return HasGpuFeature(ResolvedGpuFeatures(forGame), GpuAccuracyFeature::ExactReadback);
}

void ToggleCustomGpuBehavior(GpuAccuracyFeature feature, bool forGame)
{
    const GpuFeatureKey * key = FindFeatureKey(feature);
    if (key == nullptr)
    {
        return;
    }
    const char * id = forGame ? key->gameCustom : key->systemCustom;
    const bool automatic = HasGpuFeature(AutomaticGpuFeatures(forGame), feature);
    const int32_t stored = Store().GetInt(id);
    const bool current = stored == FollowsAutomatic ? automatic : stored != 0;
    const bool next = !current;
    Store().SetInt(id, next == automatic ? FollowsAutomatic : static_cast<int32_t>(next));
}

void ResetCustomGpuBehaviors(bool forGame)
{
    for (const GpuFeatureKey & key : gpu_feature_keys)
    {
        Store().SetInt(forGame ? key.gameCustom : key.systemCustom, FollowsAutomatic);
    }
}

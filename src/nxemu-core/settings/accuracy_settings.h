#pragma once
#include "gpu_accuracy.h"

constexpr int32_t UseSystemSetting = -1;

void SetupAccuracySettings(void);
void SaveAccuracySettings(void);
GpuAccuracy EffectiveGpuAccuracy(bool forGame);
uint32_t ResolvedGpuFeatures(bool forGame);
bool IsGpuReadbackExact(bool forGame);
void ToggleCustomGpuBehavior(GpuAccuracyFeature feature, bool forGame);
void ResetCustomGpuBehaviors(bool forGame);

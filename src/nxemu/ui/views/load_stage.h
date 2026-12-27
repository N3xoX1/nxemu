#pragma once

// What NXCoreSetting::DiskCacheLoadStage reports while a game loads: the stages of
// VideoCore::LoadCallbackStage, in the order they come.
enum class LoadStage
{
    Game,
    ReadProfile,
    ImportProfile,
    BuildProfile,
    Shaders,
    Compile,
    SearchGame,
    BuildGame,
    Launch,
};

// The stages where the driver compiles shaders, not just reads, imports or reloads them.
constexpr bool IsCompiling(LoadStage stage)
{
    return stage == LoadStage::Compile || stage == LoadStage::BuildProfile || stage == LoadStage::BuildGame;
}

#pragma once

#include <string>

// What a UiScreen shows. Only used on the UI thread.
class UiView
{
public:
    virtual ~UiView() = default;

    virtual bool Load() = 0;
    virtual void Update() = 0;
    virtual bool Animating() const = 0;
    virtual void Resized() {}
    virtual void SetInsets(int /*left*/, int /*top*/, int /*right*/, int /*bottom*/) {}
    virtual void Event(const std::string & name, const std::string & payload) = 0;
};

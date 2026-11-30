// After memory.cpp:1138: the RAII Handle whose empty value is nullptr.
#include "handle.h"

#include <utility>

struct Handle {
    HANDLE value = nullptr;
    Handle() = default;
    explicit Handle(HANDLE handle) : value(handle) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&& other) noexcept : value(std::exchange(other.value, nullptr)) {}
    Handle& operator=(Handle&& other) noexcept
    {
        if (this != &other) {
            reset();
            value = std::exchange(other.value, nullptr);
        }
        return *this;
    }
    ~Handle() { reset(); }
    void reset(HANDLE handle = nullptr)
    {
        if (value != nullptr && value != INVALID_HANDLE_VALUE)
            CloseHandle(value);
        value = handle;
    }
};

// Uses every member, so none is discarded as unused inline code.
bool openAndMove(const char* path)
{
    Handle first(openThing(path));
    Handle second(std::move(first));
    first = std::move(second);
    second.reset(openThing(path));
    return first.value != nullptr;
}

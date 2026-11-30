// After seek.cpp:396: the RAII Handle whose empty value is INVALID_HANDLE_VALUE.
#include "handle.h"

#include <utility>

class Handle
{
public:
    HANDLE value = INVALID_HANDLE_VALUE;
    Handle() = default;
    explicit Handle(HANDLE handle) : value(handle) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&& other) noexcept : value(std::exchange(other.value, INVALID_HANDLE_VALUE)) {}
    Handle& operator=(Handle&& other) noexcept
    {
        if (this != &other) {
            close();
            value = std::exchange(other.value, INVALID_HANDLE_VALUE);
        }
        return *this;
    }
    ~Handle() { close(); }
    explicit operator bool() const { return value != INVALID_HANDLE_VALUE && value != nullptr; }
    void close()
    {
        if (*this) CloseHandle(value);
        value = INVALID_HANDLE_VALUE;
    }
};

// Uses every member, so none is discarded as unused inline code.
bool openAndMoveBack(const char* path)
{
    Handle first(openThing(path));
    Handle second(std::move(first));
    first = std::move(second);
    second.close();
    return static_cast<bool>(first);
}

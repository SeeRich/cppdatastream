#pragma once

#include <atomic>
#include <cstddef>
#include <optional>
#include <utility>

namespace cppdatastream {

namespace detail {
struct BlockAccess;
}

/// @brief A shared handle to one block of data.
///
/// Copying the handle does not copy the data. Read through `*` and `->`, write through makeMut(). A moved-from
/// handle is empty and must not be read.
template <typename T>
class Block
{
public:
    /// Implicit, so that a value can be pushed directly.
    Block(T value) : Block(Adopt{}, new Control(std::move(value))) {}

    Block(const Block& other) noexcept : _control(other._control)
    {
        if(_control)
            _control->refs.fetch_add(1, std::memory_order_relaxed);
    }

    Block(Block&& other) noexcept : _control(std::exchange(other._control, nullptr)) {}

    Block& operator=(Block other) noexcept
    {
        std::swap(_control, other._control);
        return *this;
    }

    ~Block() { release(); }

    const T& operator*() const noexcept { return _control->value; }

    const T* operator->() const noexcept { return &_control->value; }

    /// @brief Write access. Copies the data first if there are other handles.
    [[nodiscard]] T& makeMut()
    {
        if(!unique())
            *this = Block(Adopt{}, new Control(_control->value));
        return _control->value;
    }

    /// @brief Moves the data out, for example to reuse a buffer. Returns nothing and keeps the handle if there are
    /// others.
    [[nodiscard]] std::optional<T> tryTake() &&
    {
        if(!unique())
            return std::nullopt;
        const Block self = std::move(*this);
        return std::move(self._control->value);
    }

private:
    friend struct detail::BlockAccess;

    struct Control
    {
        explicit Control(T data) : value(std::move(data)) {}

        std::atomic<std::size_t> refs{1};
        T value;
    };

    /// Keeps the constructor below apart from Block(0) and Block(nullptr).
    struct Adopt
    {};

    Block(Adopt, Control* control) noexcept : _control(control) {}

    /// True if this is the only handle.
    [[nodiscard]] bool unique() const noexcept
    {
        // Acquire pairs with release(): reads through other handles happened before we write.
        return _control->refs.load(std::memory_order_acquire) == 1;
    }

    void release() noexcept
    {
        if(_control && _control->refs.fetch_sub(1, std::memory_order_acq_rel) == 1)
            delete _control;
    }

    Control* _control;
};

namespace detail {

/// @brief What only the library may do with blocks.
struct BlockAccess
{
    /// An empty handle, for queue slots.
    template <typename T>
    static Block<T> empty() noexcept
    {
        return Block<T>(typename Block<T>::Adopt{}, nullptr);
    }

    /// Adds references for `count` handles at once, to be made with adopt().
    template <typename T>
    static void addRefs(const Block<T>& block, std::size_t count) noexcept
    {
        block._control->refs.fetch_add(count, std::memory_order_relaxed);
    }

    /// A handle for a reference from addRefs().
    template <typename T>
    static Block<T> adopt(const Block<T>& block) noexcept
    {
        return Block<T>(typename Block<T>::Adopt{}, block._control);
    }
};

}  // namespace detail

}  // namespace cppdatastream

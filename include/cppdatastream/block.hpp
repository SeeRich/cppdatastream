#pragma once

#include <atomic>
#include <cstddef>
#include <optional>
#include <utility>

namespace cppdatastream {

namespace detail {
struct BlockAccess;
}

/// @brief A shared handle to one block of data, the unit that flows through a pipeline.
///
/// Copying the handle bumps a reference count and never copies the data. Reading goes through
/// `*` and `->`. Writing goes through makeMut(), which is free when this is the only handle to
/// the block (the usual case in a chain) and copies the data otherwise, so a stage can never
/// change what another stage is reading.
///
/// A moved-from handle is empty and must not be read.
template <typename T>
class Block
{
public:
    /// Wraps a value in a new block. Implicit, so that a value can be pushed directly.
    Block(T value) : Block(Adopt{}, new Control(std::move(value))) {}

    /// Constructs the data in place.
    template <typename... Args>
    [[nodiscard]] static Block make(Args&&... args)
    {
        return Block(Adopt{}, new Control(std::forward<Args>(args)...));
    }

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

    /// @brief True if this is the only handle to the block.
    [[nodiscard]] bool unique() const noexcept
    {
        // Acquire pairs with the release in release(): whatever other handles read of the data
        // happened before we may write to it.
        return _control->refs.load(std::memory_order_acquire) == 1;
    }

    /// @brief Write access. Copies the data first if another handle to this block exists.
    [[nodiscard]] T& makeMut()
    {
        if(!unique())
            *this = Block(Adopt{}, new Control(_control->value));
        return _control->value;
    }

    /// @brief Takes the data out. Copies it if another handle to this block exists.
    [[nodiscard]] T take() &&
    {
        const Block self = std::move(*this);
        if(self.unique())
            return std::move(self._control->value);
        return self._control->value;
    }

    /// @brief Takes the data out if this is the only handle to the block. Otherwise returns nothing and
    /// keeps the handle. Never copies, so it also works for data that can only be moved.
    [[nodiscard]] std::optional<T> tryTake() &&
    {
        if(!unique())
            return std::nullopt;
        const Block self = std::move(*this);
        return std::move(self._control->value);
    }

    /// @brief True if both handles refer to the same block.
    [[nodiscard]] bool sameAs(const Block& other) const noexcept { return _control == other._control; }

    /// @brief False for a moved-from handle.
    explicit operator bool() const noexcept { return _control != nullptr; }

private:
    friend struct detail::BlockAccess;

    struct Control
    {
        template <typename... Args>
        explicit Control(Args&&... args) : value(std::forward<Args>(args)...)
        {}

        std::atomic<std::size_t> refs{1};
        T value;
    };

    /// Keeps the constructor below out of the way of Block(0) and Block(nullptr).
    struct Adopt
    {};

    Block(Adopt, Control* control) noexcept : _control(control) {}

    void release() noexcept
    {
        if(_control && _control->refs.fetch_sub(1, std::memory_order_acq_rel) == 1)
            delete _control;
    }

    Control* _control;
};

namespace detail {

/// @brief Lets the library handle blocks in ways that user code should not.
struct BlockAccess
{
    /// An empty handle, for queue slots.
    template <typename T>
    static Block<T> empty() noexcept
    {
        return Block<T>(typename Block<T>::Adopt{}, nullptr);
    }

    /// Adds references for `count` handles at once. Collect them with adopt().
    template <typename T>
    static void addRefs(const Block<T>& block, std::size_t count) noexcept
    {
        block._control->refs.fetch_add(count, std::memory_order_relaxed);
    }

    /// Another handle for a reference added by addRefs().
    template <typename T>
    static Block<T> adopt(const Block<T>& block) noexcept
    {
        return Block<T>(typename Block<T>::Adopt{}, block._control);
    }
};

}  // namespace detail

}  // namespace cppdatastream

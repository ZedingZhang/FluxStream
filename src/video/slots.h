#pragma once

#include <array>
#include <optional>
#include <stdexcept>

namespace flux {

// A busy driver has not accepted the picture. Preserve that slot (including
// the original mapping and QP bytes) until it accepts or retries run out.
template<class Status>
Status retry_busy(Status busy, auto submit, auto backoff)
{
    for (unsigned retries = 0; ; ++retries) {
        const auto status = submit();
        if (status != busy || retries == 4)
            return status;
        backoff();
    }
}

// One writer, one completion thread, FIFO retrieval. The caller holds the lock.
// An output remains owned by its slot until receive() takes the compressed bytes.
class EncoderSlots {
public:
    static constexpr unsigned capacity = 4;
    explicit EncoderSlots(bool async) : count(async ? capacity : 1) {}
    const unsigned count;

    std::optional<unsigned> available() const { return closed_ ? std::nullopt : find(write_, Free); }
    std::optional<unsigned> pending() const { return find(read_, Submitted); }
    std::optional<unsigned> ready() const { return find(take_, Completed); }
    bool empty() const { return states_[take_] == Free; }
    bool closed() const { return closed_; }

    // Only the first close issues EOS. Submitted slots can still retire.
    bool close()
    {
        if (closed_)
            return false;
        closed_ = true;
        return true;
    }

    void copied(unsigned index) { change(index, write_, Free, Copied); }
    void submitted(unsigned index)
    {
        change(index, write_, Copied, Submitted);
        write_ = (write_ + 1) % count;
    }
    void completed(unsigned index)
    {
        change(index, read_, Submitted, Completed);
        read_ = (read_ + 1) % count;
    }
    void release(unsigned index)
    {
        change(index, take_, Completed, Free);
        take_ = (take_ + 1) % count;
    }

private:
    enum State { Free, Copied, Submitted, Completed };
    std::array<State, capacity> states_{};
    bool closed_ = false;
    unsigned write_ = 0, read_ = 0, take_ = 0;

    std::optional<unsigned> find(unsigned index, State state) const
    {
        if (states_[index] == state)
            return index;
        return std::nullopt;
    }

    void change(unsigned index, unsigned expected, State from, State to)
    {
        if ((closed_ && (to == Copied || to == Submitted)) || index != expected || states_[index] != from)
            throw std::logic_error("NVENC slot transition out of order");
        states_[index] = to;
    }
};

} // namespace flux

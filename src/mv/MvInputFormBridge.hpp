#pragma once

#include "mv/MvTypes.hpp"

#include <cstddef>
#include <deque>
#include <string>
#include <string_view>

namespace winter::mv {

// Parsed `111_InputForm` plugin command arguments, e.g.:
//   `InputForm x=270;y=170;n=1;max=4;btn_x=0;btn_y=30;init_n=1;`
struct ParsedInputFormArgs {
    int x = 270;
    int y = 170;
    int actor_id = 1;       // `n`: target actor/variable slot (actor 1, default "弟弟")
    int init_actor_id = 1;  // `init_n`: actor id supplying the initial text (0 = none)
    std::size_t max_chars = 4u;
};

// Pure parser + request sanitizer bridging `111_InputForm` to `IMvInputFormProvider`.
class MvInputFormBridge {
public:
    // Parses the semicolon-delimited parameter string after `InputForm`.
    [[nodiscard]] static ParsedInputFormArgs parse_args(std::string_view arg_text) noexcept;

    // Runs `provider` (if non-null) and guarantees the result passes `SwitchSwkbd::finalize`
    // (valid UTF-8, no control chars, <= max_chars codepoints, blank/cancel -> initial_text).
    [[nodiscard]] static MvInputFormResult execute(IMvInputFormProvider* provider,
                                                   const MvInputFormRequest& req);
};

// Headless deterministic provider for unit tests and `winter_proof` automation.
class PresetInputFormProvider final : public IMvInputFormProvider {
public:
    PresetInputFormProvider() = default;
    explicit PresetInputFormProvider(std::string default_reply)
        : default_reply_(std::move(default_reply)) {}

    void push_reply(bool submitted, std::string text);
    void clear_queue();

    MvInputFormResult prompt(const MvInputFormRequest& req) override;

    [[nodiscard]] std::size_t prompt_count() const noexcept { return prompt_count_; }
    [[nodiscard]] const MvInputFormRequest& last_request() const noexcept { return last_req_; }

private:
    struct Entry {
        bool submitted = true;
        std::string text;
    };

    std::string default_reply_;
    std::deque<Entry> queue_;
    std::size_t prompt_count_ = 0u;
    MvInputFormRequest last_req_{};
};

// Native Switch system keyboard provider delegating straight to `platform::SwitchSwkbd::show`.
class SwkbdInputFormProvider final : public IMvInputFormProvider {
public:
    MvInputFormResult prompt(const MvInputFormRequest& req) override;
};

} // namespace winter::mv

#include "mv/MvInputFormBridge.hpp"

#include "platform/SwitchSwkbd.hpp"

#include <algorithm>
#include <utility>

namespace winter::mv {

namespace {

std::string_view trim_ascii(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
        s.remove_prefix(1u);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
        s.remove_suffix(1u);
    }
    return s;
}

bool parse_int(std::string_view s, int& out) noexcept {
    s = trim_ascii(s);
    if (s.empty()) return false;
    bool neg = false;
    std::size_t i = 0u;
    if (s[0] == '-') {
        neg = true;
        i = 1u;
    } else if (s[0] == '+') {
        i = 1u;
    }
    if (i >= s.size()) return false;
    long long acc = 0;
    for (; i < s.size(); ++i) {
        if (s[i] < '0' || s[i] > '9') return false;
        acc = acc * 10 + (s[i] - '0');
        if (acc > 1000000LL) return false;
    }
    out = static_cast<int>(neg ? -acc : acc);
    return true;
}

platform::SwkbdRequest to_swkbd_request(const MvInputFormRequest& req) {
    platform::SwkbdRequest sw{};
    sw.header_text = req.header_text.empty() ? std::string("请输入主人公的名字") : req.header_text;
    sw.initial_text = req.initial_text;
    sw.max_chars = std::clamp<std::size_t>(req.max_chars == 0u ? 4u : req.max_chars, 1u,
                                           platform::SwitchSwkbd::kMaxCharsLimit);
    return sw;
}

} // namespace

ParsedInputFormArgs MvInputFormBridge::parse_args(std::string_view arg_text) noexcept {
    ParsedInputFormArgs out{};
    std::size_t i = 0u;
    while (i < arg_text.size()) {
        std::size_t sep = arg_text.find(';', i);
        if (sep == std::string_view::npos) sep = arg_text.size();
        const std::string_view token = trim_ascii(arg_text.substr(i, sep - i));
        const std::size_t eq = token.find('=');
        if (eq != std::string_view::npos) {
            const std::string_view k = trim_ascii(token.substr(0u, eq));
            const std::string_view v = trim_ascii(token.substr(eq + 1u));
            int num = 0;
            if (parse_int(v, num)) {
                if (k == "x") {
                    out.x = num;
                } else if (k == "y") {
                    out.y = num;
                } else if (k == "n" || k == "v") {
                    if (num >= 1) out.actor_id = num;
                } else if (k == "init_n") {
                    out.init_actor_id = std::max(0, num);
                } else if (k == "max") {
                    if (num >= 1) {
                        out.max_chars = std::min<std::size_t>(static_cast<std::size_t>(num),
                                                              platform::SwitchSwkbd::kMaxCharsLimit);
                    }
                }
            }
        }
        i = sep + 1u;
    }
    return out;
}

MvInputFormResult MvInputFormBridge::execute(IMvInputFormProvider* provider,
                                             const MvInputFormRequest& req) {
    const platform::SwkbdRequest sw_req = to_swkbd_request(req);
    if (!provider) {
        const auto fin = platform::SwitchSwkbd::finalize(true, sw_req.initial_text, sw_req);
        return MvInputFormResult{fin.submitted, fin.text};
    }
    const MvInputFormResult raw = provider->prompt(req);
    const auto fin = platform::SwitchSwkbd::finalize(raw.submitted, raw.text, sw_req);
    return MvInputFormResult{fin.submitted, fin.text};
}

void PresetInputFormProvider::push_reply(bool submitted, std::string text) {
    queue_.push_back(Entry{submitted, std::move(text)});
}

void PresetInputFormProvider::clear_queue() { queue_.clear(); }

MvInputFormResult PresetInputFormProvider::prompt(const MvInputFormRequest& req) {
    ++prompt_count_;
    last_req_ = req;
    const platform::SwkbdRequest sw_req = to_swkbd_request(req);
    bool submitted = true;
    std::string raw_text = default_reply_.empty() ? req.initial_text : default_reply_;
    if (!queue_.empty()) {
        submitted = queue_.front().submitted;
        raw_text = std::move(queue_.front().text);
        queue_.pop_front();
    }
    const auto fin = platform::SwitchSwkbd::finalize(submitted, raw_text, sw_req);
    return MvInputFormResult{fin.submitted, fin.text};
}

MvInputFormResult SwkbdInputFormProvider::prompt(const MvInputFormRequest& req) {
    const platform::SwkbdResult res = platform::SwitchSwkbd::show(to_swkbd_request(req));
    return MvInputFormResult{res.submitted, res.text};
}

} // namespace winter::mv

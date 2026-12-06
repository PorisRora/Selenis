// SPDX-License-Identifier: GPL-3.0-or-later
// Included inside iet.cpp's private namespace to share its one owning builder
// and conditional lowering. This frontend never executes Lua or Resources.
class NativeIetReader {
public:
    NativeIetReader(std::string_view bytes, std::string_view source, IetParserOptions options)
        : options_(options) {
        (void)engine_charset(static_cast<std::int32_t>(options_.charset));
        if (!options_.max_work_bytes || options_.max_work_bytes > 64 * 1024 * 1024
            || !options_.max_warnings || options_.max_warnings > 4096
            || !options_.max_warning_bytes || options_.max_warning_bytes > 1024 * 1024)
            throw std::invalid_argument("native-profile IET limits are invalid");
        const auto end = bytes.find('\0');
        input_ = bytes.substr(0, end == bytes.npos ? bytes.size() : end);
        state_.document.source = source_name(source, false);
        state_.decoded_bytes = state_.document.source.size();
        if (options_.charset == EngineCharset::utf8) {
            // The native byte-span cursor is not a Unicode validator. An
            // explicitly declared UTF8 producer must supply valid UTF8 within
            // its selected C prefix, including raw Lua/comment bytes. This is
            // Bridge ingress policy, not evidence of native invalid-byte rules.
            const auto* begin = input_.empty() ? "" : input_.data();
            peg::memory_input<peg::tracking_mode::eager, peg::eol::lf> encoding(
                begin, input_.size(), state_.document.source);
            try { peg::parse<peg::must<peg::star<peg::utf8::any>, peg::eof>>(encoding); }
            catch (const peg::parse_error& error) {
                invalid(error.positions().front(), "declared UTF8 IET prefix requires valid UTF-8");
            }
        }
    }
    IetDocument parse() {
        records();
        if (!state_.conditionals.empty())
            invalid(state_.conditionals.back().opened, "conditional if has no closing /if");
        // Every retained record, including shared conditional lowering and
        // injected hooks, owns the selected physical script byte domain.
        for (auto& block : state_.document.blocks) block.string_charset = options_.charset;
        return std::move(state_.document);
    }
private:
    IetParserOptions options_;
    Decoding state_;
    std::string_view input_;
    std::size_t cursor_ = 0, line_ = 1, column_ = 1;
    std::size_t outer_offset_ = 0, work_bytes_ = 0, warning_bytes_ = 0;
    bool line_head_ = true, injecting_ = false, automatic_lines_ = true;
    std::string line_prefixes_ = "*";
    std::string blank_body_, head_body_, tail_body_;
    std::map<std::string, std::string> suffix_bodies_;

    peg::position position(std::size_t offset) const {
        return {injecting_ ? outer_offset_ : offset, line_, column_, state_.document.source};
    }
    bool end() const noexcept { return cursor_ == input_.size(); }
    char current() const noexcept { return end() ? '\0' : input_[cursor_]; }
    bool at(std::string_view literal) const noexcept {
        return literal.size() <= input_.size() - cursor_
            && input_.substr(cursor_, literal.size()) == literal;
    }
    void charge(std::size_t bytes) {
        if (bytes > options_.max_work_bytes - work_bytes_)
            limit(position(cursor_), "native-profile IET scan work budget exceeded");
        work_bytes_ += bytes;
    }
    std::size_t span() const { return engine_character_size(options_.charset, input_, cursor_); }
    void advance(std::size_t bytes) {
        if (!bytes || bytes > input_.size() - cursor_)
            invalid(position(cursor_), "invalid IET scanner progress");
        charge(bytes);
        // Only a standalone LF is a newline in the raw charset cursor.
        if (bytes == 1 && current() == '\n') { ++line_; column_ = 1; line_head_ = true; }
        else { column_ += bytes; line_head_ = false; }
        cursor_ += bytes;
        if (line_ > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max()))
            limit(position(cursor_), "physical IET line exceeds positive int32");
    }
    void ignored(std::size_t bytes) {
        const auto head = line_head_;
        advance(bytes);
        line_head_ = head;
    }
    bool whitespace(bool spaces, bool lines) {
        bool changed = false;
        for (;;) {
            if (current() == '\t' || current() == '\r') { ignored(1); changed = true; }
            else if ((spaces && current() == ' ') || (lines && current() == '\n')) {
                advance(1); changed = true;
            } else if (at("//") || current() == ';') {
                while (!end() && current() != '\n') advance(span());
                changed = true;
            } else if (at("/*")) {
                advance(1); advance(1);
                while (!end() && !at("*/")) advance(span());
                if (end()) invalid(position(cursor_), "unterminated IET block comment");
                advance(1); advance(1); changed = true;
            } else return changed;
        }
    }
    void append(std::string& output, std::string_view bytes) {
        if (bytes.size() > maximum_value_bytes - output.size())
            limit(position(cursor_), "native-profile IET token exceeds 16 KiB");
        output.append(bytes.data(), bytes.size());
    }
    // Delimiter-first quoted/line operand reader; comments stay literal here.
    std::string to(char delimiter, bool stop_at_lf = false) {
        std::string output;
        while (!end() && current() != delimiter && !(stop_at_lf && current() == '\n')) {
            if (current() == '\\') {
                advance(1);
                if (end()) invalid(position(cursor_), "terminal IET escape");
            }
            const auto count = span();
            append(output, input_.substr(cursor_, count));
            advance(count);
        }
        return output;
    }
    std::string token(std::string_view delimiters) {
        std::string output;
        while (!end()) {
            if (delimiters.find(current()) != delimiters.npos || current() == ' ' || current() == '\n') break;
            if (whitespace(false, false)) break;
            if (end()) break;
            if (current() == '\\') {
                advance(1);
                if (end()) invalid(position(cursor_), "terminal IET token escape");
            }
            const auto count = span();
            append(output, input_.substr(cursor_, count));
            advance(count);
        }
        return output;
    }
    void warning(std::string_view code, std::string message, std::size_t offset) {
        if (state_.document.warnings.size() == options_.max_warnings
            || code.size() > options_.max_warning_bytes - warning_bytes_
            || message.size() > options_.max_warning_bytes - warning_bytes_ - code.size())
            limit(position(offset), "IET warning count/byte budget exceeded");
        warning_bytes_ += code.size() + message.size();
        state_.document.warnings.push_back({static_cast<std::int32_t>(line_),
            injecting_ ? outer_offset_ : offset, std::string(code), std::move(message)});
    }
    void emit(std::string name, std::map<std::string, std::string> fields, std::size_t start) {
        const auto where = position(start);
        state_.begin(where, false);
        state_.pending.name = std::move(name);
        state_.pending.parameters = std::move(fields);
        state_.finish(where);
    }
    static std::string value(const std::map<std::string, std::string>& fields, std::string_view key) {
        const auto found = fields.find(std::string(key));
        return found == fields.end() ? std::string{} : found->second;
    }
    static bool decimal_nonzero(std::string_view text) {
        std::size_t i = 0;
        while (i < text.size() && (text[i] == ' ' || text[i] == '\t' || text[i] == '\r' || text[i] == '\n')) ++i;
        const bool negative = i < text.size() && text[i] == '-';
        if (i < text.size() && (text[i] == '+' || text[i] == '-')) ++i;
        const std::uint64_t maximum = negative ? UINT64_C(2147483648) : UINT64_C(2147483647);
        std::uint64_t value = 0;
        while (i < text.size() && text[i] >= '0' && text[i] <= '9') {
            const auto digit = static_cast<unsigned>(text[i++] - '0');
            if (value > (maximum - digit) / 10)
                throw std::invalid_argument("&linetag allow exceeds the admitted signed-int domain");
            value = value * 10 + digit;
        }
        return value != 0;
    }
    bool preprocessing(const std::string& name, const std::map<std::string, std::string>& fields,
                       std::size_t start) {
        if (name.empty() || name.front() != '&') return false;
        if (name == "&linetag") {
            const auto allow = value(fields, "allow");
            const auto prefix = value(fields, "prefix");
            if (!decimal_nonzero(allow)) { automatic_lines_ = false; line_prefixes_ = "*"; }
            else if (!prefix.empty()) { automatic_lines_ = false; line_prefixes_ = "*" + prefix.substr(0, 1); }
            else { automatic_lines_ = true; line_prefixes_ = "*"; }
        } else if (name == "&autoinsert") {
            const auto target = value(fields, "target");
            auto body = value(fields, "command");
            if (target == "blankline") blank_body_ = std::move(body);
            else if (target == "linehead") head_body_ = std::move(body);
            else if (target == "lineend") tail_body_ = std::move(body);
        } else if (name == "&scpsupport") {
            const auto mode = value(fields, "mode");
            if (fields.empty() || mode == "init") suffix_bodies_.clear();
            else if (mode == "add" || mode == "addsp") {
                auto command = value(fields, "command");
                auto body = !command.empty() && command.front() == '@' ? std::string("@") : "[" + command + "]";
                const auto key = value(fields, "char");
                if (suffix_bodies_.find(key) == suffix_bodies_.end() && suffix_bodies_.size() == 128)
                    limit(position(start), "IET text-tail hook count exceeds 128");
                suffix_bodies_.insert_or_assign(key, std::move(body));
            } else warning("iet_preprocessing_mode", "unsupported &scpsupport mode", start);
        } else warning("iet_preprocessing_unknown", "unknown preprocessing command: " + name, start);
        return true;
    }
    void command(std::string name, std::map<std::string, std::string> fields, std::size_t start) {
        if (preprocessing(name, fields, start)) return;
        if (name.empty()) { warning("iet_empty_command", "empty IET command", start); return; }
        emit(std::move(name), std::move(fields), start);
    }
    void bracket() {
        const auto start = cursor_;
        advance(1);
        whitespace(true, false);
        auto name = token("]");
        if (name.size() > maximum_identifier_bytes) limit(position(start), "IET command name exceeds 128 bytes");
        std::map<std::string, std::string> fields;
        std::size_t positional = 0;
        for (;;) {
            whitespace(true, true);
            if (end()) invalid(position(start), "unclosed IET bracket command");
            if (current() == ']') { advance(1); break; }
            auto key = token("=]");
            whitespace(true, true);
            std::string data;
            if (current() == '=') {
                advance(1); whitespace(true, true);
                if (current() == '"') {
                    advance(1); data = to('"');
                    if (end()) invalid(position(start), "unclosed IET quoted value");
                    advance(1);
                } else data = token("]");
            } else {
                data = std::move(key); key = std::to_string(positional++);
            }
            if (key.empty() || key.size() > maximum_identifier_bytes)
                invalid(position(start), "IET parameter key is empty or exceeds 128 bytes");
            if (fields.find(key) == fields.end() && fields.size() == maximum_attributes)
                limit(position(start), "IET parameter count exceeds 128");
            fields.insert_or_assign(std::move(key), std::move(data));
        }
        if (name == "lua") {
            if (!fields.empty()) invalid(position(start), "raw Lua header fields are outside this profile");
            const auto begin = cursor_;
            const auto close = input_.find("[/lua]", begin);
            if (close == input_.npos) invalid(position(start), "raw Lua block has no closing sentinel");
            if (close - begin > maximum_value_bytes) limit(position(start), "raw Lua body exceeds 16 KiB");
            fields.emplace("script", std::string(input_.substr(begin, close - begin)));
            while (cursor_ < close + 6) advance(1);
        } else if (name == "/lua") invalid(position(start), "isolated Lua closing tag");
        command(std::move(name), std::move(fields), start);
    }
    void line_command(char prefix, bool consume_prefix) {
        const auto start = cursor_;
        if (consume_prefix) advance(1);
        whitespace(true, false);
        auto name = token("");
        if (name.size() > maximum_identifier_bytes) limit(position(start), "IET line command exceeds 128 bytes");
        std::vector<std::string> operands;
        whitespace(true, false);
        while (!end() && current() != '\n') {
            if (current() == ',') advance(1);
            if (operands.size() == maximum_attributes) limit(position(start), "IET line operands exceed 128");
            operands.push_back(to(',', true));
            if (end() || current() == '\n') break;
        }
        if (current() == '\n') advance(1);
        if (name.empty()) return;
        if (prefix == '*') {
            const auto existing = state_.document.labels.find(name);
            if (existing == state_.document.labels.end()) {
                state_.label_budget(position(start));
                if (name.size() > maximum_decoded_bytes - state_.decoded_bytes)
                    limit(position(start), "IET labels exceed decoded byte budget");
                state_.decoded_bytes += name.size();
            }
            state_.document.labels.insert_or_assign(std::move(name), state_.document.blocks.size());
            return;
        }
        std::map<std::string, std::string> fields;
        if (!operands.empty() && !options_.tag_configuration) {
            warning("iet_tag_configuration_missing", "line command operands require tag.ini", start); return;
        }
        for (std::size_t i = 0; i < operands.size(); ++i) {
            auto alias = options_.tag_configuration->get_string(name, std::to_string(i));
            if (alias.empty()) {
                warning("iet_line_alias_missing", "line operand alias missing for " + name, start); return;
            }
            if (alias.size() > maximum_identifier_bytes) limit(position(start), "IET line alias exceeds 128 bytes");
            fields.insert_or_assign(std::move(alias), std::move(operands[i]));
        }
        command(std::move(name), std::move(fields), start);
    }
    void inject(const std::string& configured, std::size_t start) {
        if (injecting_ || configured.empty()) return;
        // Take an owning copy: injected preprocessing can replace this field.
        const auto body = configured.substr(0, configured.find('\0'));
        const auto previous_input = input_;
        const auto previous_cursor = cursor_, previous_column = column_;
        const auto previous_head = line_head_;
        input_ = body; cursor_ = 0; column_ = 1; line_head_ = true;
        injecting_ = true; outer_offset_ = start;
        try { records(); }
        catch (...) {
            input_ = previous_input; cursor_ = previous_cursor; column_ = previous_column;
            line_head_ = previous_head; injecting_ = false; throw;
        }
        input_ = previous_input; cursor_ = previous_cursor; column_ = previous_column;
        // The native hook restores its three cursor pointers and line-head
        // word, but not the current-line word: injected LF remains counted.
        line_head_ = previous_head; injecting_ = false;
    }
    void text() {
        const auto start = cursor_;
        if (line_head_) inject(head_body_, start);
        std::string data, last_character;
        std::optional<std::size_t> protected_leading_space;
        while (!end()) {
            if (current() == '\n' || current() == '@' || current() == '[') break;
            if (whitespace(false, false)) continue;
            if (end()) break;
            if (current() == '\\') {
                const bool only_spaces = data.find_first_not_of(' ') == data.npos;
                advance(1);
                if (end()) invalid(position(start), "terminal IET text escape");
                if (only_spaces && current() == ' ' && !protected_leading_space)
                    protected_leading_space = data.size();
            }
            const auto count = span();
            last_character.assign(input_.data() + cursor_, count);
            append(data, last_character);
            advance(count);
        }
        if (protected_leading_space) data.erase(0, *protected_leading_space);
        else {
            const auto first = data.find_first_not_of(' ');
            data.erase(0, first == data.npos ? data.size() : first);
        }
        if (!data.empty()) emit("print", {{"data", std::move(data)}}, start);
        if (current() == '\n') {
            const auto found = suffix_bodies_.find(last_character);
            if (found != suffix_bodies_.end()) inject(found->second, start);
            else {
                const auto fallback = suffix_bodies_.find("");
                if (fallback != suffix_bodies_.end()) inject(fallback->second, start);
            }
            inject(tail_body_, start);
            advance(1);
        }
    }
    void records() {
        while (!end()) {
            whitespace(false, false);
            if (end()) break;
            const auto before = cursor_;
            const auto byte = current();
            if (byte == '\n') { inject(blank_body_, cursor_); advance(1); }
            else if (byte == '@') { const auto start = cursor_; advance(1); emit("@", {}, start); }
            else if (byte == '[') bracket();
            else if (line_head_ && line_prefixes_.find(byte) != line_prefixes_.npos) line_command(byte, true);
            else if (line_head_ && automatic_lines_ && ((byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') || byte == '&'))
                line_command(byte, false);
            else text();
            if (cursor_ == before) invalid(position(cursor_), "IET dispatcher made no progress");
        }
    }
};

// Bot::handle на фейках TelegramApi/AuthApi/ReportsApi/LinkStore — без сети
// и базы.
#include "bot.hpp"

#include <atomic>
#include <cstdio>
#include <iostream>
#include <map>
#include <stdexcept>
#include <tuple>
#include <utility>
#include <vector>

#include "card.hpp"
#include "expense/text.hpp"
#include "test_framework.hpp"
#include "util/metrics.hpp"
#include "util/uuid.hpp"

using nlohmann::json;

namespace {

class FakeTelegram final : public telegram::TelegramApi {
public:
    std::vector<telegram::Update> get_updates(std::int64_t, int) override { return {}; }
    std::int64_t send_message(std::int64_t chat_id, const std::string& text,
                              const telegram::Keyboard& keyboard) override {
        sent.emplace_back(chat_id, text);
        keyboards.push_back(keyboard);
        return next_message_id++;
    }
    void edit_message(std::int64_t chat_id, std::int64_t message_id, const std::string& text,
                      const telegram::Keyboard& keyboard) override {
        edits.push_back({chat_id, message_id, text, keyboard});
    }
    void answer_callback(const std::string& callback_id, const std::string& text, bool alert) override {
        answers.push_back({callback_id, text, alert});
    }
    void set_my_commands(const std::vector<telegram::BotCommand>& c) override { commands = c; }
    std::vector<telegram::BotCommand> commands;

    struct Edit {
        std::int64_t chat_id;
        std::int64_t message_id;
        std::string text;
        telegram::Keyboard keyboard;
    };
    struct Answer {
        std::string callback_id;
        std::string text;
        bool alert;
    };
    std::vector<std::pair<std::int64_t, std::string>> sent;
    std::vector<telegram::Keyboard> keyboards; // клавиатура каждого sent
    std::vector<Edit> edits;
    std::vector<Answer> answers;
    std::int64_t next_message_id = 100;
};

class FakeAuth final : public auth::AuthApi {
public:
    auth::ExchangeResult exchange(const std::string& code, std::int64_t tg_user_id,
                                  const std::string& tg_username) override {
        calls.push_back({code, tg_user_id, tg_username});
        return next;
    }
    // Каждый выпуск — новый токен: access-1, access-2, ...
    auth::TokenResult token(std::int64_t tg_user_id) override {
        token_calls.push_back(tg_user_id);
        auth::TokenResult r;
        r.status = token_status;
        if (r.status == auth::TokenResult::Status::Ok) {
            ++issued;
            r.access_token = "access-" + std::to_string(issued);
            r.expires_in = 300;
        }
        return r;
    }
    bool unlink(std::int64_t tg_user_id) override {
        unlinks.push_back(tg_user_id);
        return unlink_ok;
    }

    struct Call {
        std::string code;
        std::int64_t tg_user_id;
        std::string tg_username;
    };
    std::vector<Call> calls;
    auth::ExchangeResult next;
    auth::TokenResult::Status token_status = auth::TokenResult::Status::Ok;
    std::vector<std::int64_t> token_calls;
    std::vector<std::int64_t> unlinks;
    bool unlink_ok = true;
    int issued = 0;
};

// Ответы по префиксу пути; запоминает, с каким токеном и куда ходили.
class FakeReports final : public reports::ReportsApi {
public:
    reports::Response get(const std::string& path_and_query, const std::string& access_token) override {
        calls.emplace_back(path_and_query, access_token);
        if (unauthorized_tokens.count(access_token) != 0) return reports::Response{401, json::object(), "HTTP 401"};
        for (const auto& [prefix, body] : routes) {
            if (path_and_query.compare(0, prefix.size(), prefix) == 0) return reports::Response{200, body, ""};
        }
        return reports::Response{500, json::object(), "no route"};
    }

    std::vector<std::pair<std::string, json>> routes;
    std::unordered_set<std::string> unauthorized_tokens;
    std::vector<std::pair<std::string, std::string>> calls;
};

// Запоминает вызовы; на токен из unauthorized_tokens — 401, иначе next.
class FakeWallet final : public wallet::WalletApi {
public:
    wallet::PushResult push_expense(const wallet::Expense& e, const std::string& access_token) override {
        calls.emplace_back(e, access_token);
        if (unauthorized_tokens.count(access_token) != 0) {
            wallet::PushResult r;
            r.status = wallet::PushResult::Status::Unauthorized;
            r.http_status = 401;
            return r;
        }
        return next;
    }
    std::vector<std::pair<wallet::Expense, std::string>> calls;
    wallet::PushResult next;
    std::unordered_set<std::string> unauthorized_tokens;
};

class FakeStore final : public links::LinkStore {
public:
    void save_link(const links::Link& link) override { links[link.tg_user_id] = link; }
    std::optional<links::Link> find_link(std::int64_t id) override {
        auto it = links.find(id);
        if (it == links.end()) return std::nullopt;
        return it->second;
    }
    void set_default_wallet(std::int64_t id, const std::string& uuid) override {
        links.at(id).default_wallet_uuid = uuid;
    }
    void set_tz(std::int64_t id, const std::string& tz) override { links.at(id).tz = tz; }
    void delete_link(std::int64_t id) override { links.erase(id); }
    std::int64_t load_offset() override { return offset; }
    void save_offset(std::int64_t o) override { offset = o; }

    std::map<std::int64_t, links::Link> links;
    std::int64_t offset = 0;
};

constexpr std::int64_t kUser = 211959201;
const std::string kCode = "Ab-_09Ab-_09Ab-_09Ab-_09Ab-_09Ab";

telegram::Update private_message(const std::string& text, std::int64_t from = kUser) {
    telegram::Update u;
    u.update_id = 1;
    u.has_message = true;
    u.chat_id = from;
    u.chat_type = "private";
    u.from_id = from;
    u.from_username = "ivan";
    u.text = text;
    return u;
}

auth::ExchangeResult ok_exchange(const std::string& user_id = "user-1") {
    auth::ExchangeResult r;
    r.status = auth::ExchangeResult::Status::Ok;
    r.user_id = user_id;
    r.device_id = "device-1";
    return r;
}

struct Harness {
    FakeTelegram tg;
    FakeAuth auth;
    FakeReports reports;
    FakeWallet wallet;
    FakeStore store;
    bot::Config config;
    std::unique_ptr<bot::Bot> bot;
    std::time_t now = 1790000000; // 2026-09-21 ~14:13 UTC, в Москве 17:13

    Harness() {
        config.bot_username = "WalletTransaction_bot";
        config.default_tz = "Europe/Moscow";
        config.clock = [this] { return now; };
        rebuild();
    }
    void rebuild() { bot = std::make_unique<bot::Bot>(tg, auth, reports, wallet, store, config); }
    std::string last_reply() const { return tg.sent.empty() ? std::string{} : tg.sent.back().second; }

    // Настройки, как будто /start прошёл раньше (в прошлом запуске бота —
    // кеша токенов нет, первый же запрос к отчётам пойдёт за токеном).
    void link(const std::string& default_wallet = "") {
        links::Link l;
        l.tg_user_id = kUser;
        l.chat_id = kUser;
        l.user_id = "user-1";
        l.device_id = "device-1";
        l.tz = "Europe/Moscow";
        l.default_wallet_uuid = default_wallet;
        store.save_link(l);
    }
};

json wallets_json() {
    return json::parse(R"({"accounts": [
      {"uuid": "w-1", "name": "Тинькофф", "kind": "wallet", "system_kind": 0, "is_archived": false,
       "icon_sha256": "", "currency_uuid": "c-rub", "iso_code": "RUB", "symbol": "₽", "precision": "2"},
      {"uuid": "w-2", "name": "Revolut", "kind": "wallet", "system_kind": 0, "is_archived": false,
       "icon_sha256": "", "currency_uuid": "c-usd", "iso_code": "USD", "symbol": "$", "precision": "2"}
    ]})");
}

// Кошельки и категории одним ответом — как GET /api/reports/accounts без kind.
json accounts_json() {
    json a = wallets_json();
    for (const auto& [uuid, name, system_kind] : std::vector<std::tuple<std::string, std::string, int>>{
             {"c-1", "Кафе", 0}, {"c-2", "Кафе и рестораны", 0}, {"c-3", "Продукты", 0}, {"c-4", "Transfer", 1}}) {
        a["accounts"].push_back({{"uuid", uuid}, {"name", name}, {"kind", "category"}, {"system_kind", system_kind},
                                 {"iso_code", ""}, {"symbol", ""}, {"precision", ""}});
    }
    return a;
}

std::size_t count_calls(const FakeReports& r, const std::string& prefix) {
    std::size_t n = 0;
    for (const auto& c : r.calls) {
        if (c.first.compare(0, prefix.size(), prefix) == 0) ++n;
    }
    return n;
}

} // namespace

TEST(start_with_code_links_chat) {
    Harness h;
    h.auth.next = ok_exchange();
    h.bot->handle(private_message("/start " + kCode));

    REQUIRE(h.auth.calls.size() == 1u);
    CHECK_EQ(h.auth.calls[0].code, kCode);
    CHECK_EQ(h.auth.calls[0].tg_user_id, kUser);
    CHECK_EQ(h.auth.calls[0].tg_username, std::string("ivan"));

    auto link = h.store.find_link(kUser);
    REQUIRE(link.has_value());
    CHECK_EQ(link->user_id, std::string("user-1"));
    CHECK_EQ(link->device_id, std::string("device-1"));
    CHECK_EQ(link->chat_id, kUser);
    CHECK_EQ(link->tz, std::string("Europe/Moscow"));
    CHECK(h.auth.token_calls.empty()); // токен — только когда понадобится

    CHECK_EQ(h.last_reply(), std::string(bot::texts::kLinked));
}

TEST(relink_same_user_keeps_tz_and_default_wallet) {
    Harness h;
    links::Link old;
    old.tg_user_id = kUser;
    old.user_id = "user-1";
    old.tz = "Asia/Tbilisi";
    old.default_wallet_uuid = "wallet-uuid";
    h.store.save_link(old);

    h.auth.next = ok_exchange("user-1");
    h.bot->handle(private_message("/start " + kCode));
    auto link = h.store.find_link(kUser);
    REQUIRE(link.has_value());
    CHECK_EQ(link->tz, std::string("Asia/Tbilisi"));
    CHECK_EQ(link->default_wallet_uuid, std::string("wallet-uuid"));
}

TEST(relink_other_user_keeps_tz_drops_default_wallet_and_cached_token) {
    Harness h;
    h.link("wallet-uuid");
    h.store.set_tz(kUser, "Asia/Tbilisi");
    // Токен прежнего пользователя уже в кеше.
    h.reports.routes = {{"/api/reports/accounts", json::parse(R"({"accounts": []})")}};
    h.bot->handle(private_message("/categories"));
    REQUIRE(h.auth.token_calls.size() == 1u);

    h.auth.next = ok_exchange("user-2");
    h.bot->handle(private_message("/start " + kCode));
    auto link = h.store.find_link(kUser);
    REQUIRE(link.has_value());
    CHECK_EQ(link->user_id, std::string("user-2"));
    CHECK_EQ(link->tz, std::string("Asia/Tbilisi"));
    CHECK(link->default_wallet_uuid.empty());
    // Токен прежнего пользователя из кеша выброшен — следующая команда
    // берёт новый (уже для user-2).
    h.bot->handle(private_message("/categories"));
    CHECK_EQ(h.auth.token_calls.size(), 2u);
    // Прежнюю связку в google-auth заменил сам обмен кода — бот ничего не
    // отзывает сам.
    CHECK(h.auth.unlinks.empty());
}

TEST(start_with_rejected_code_does_not_link) {
    Harness h;
    h.auth.next.status = auth::ExchangeResult::Status::CodeRejected;
    h.bot->handle(private_message("/start " + kCode));
    CHECK(!h.store.find_link(kUser).has_value());
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kCodeRejected));
}

TEST(start_when_auth_unavailable_says_so) {
    Harness h;
    h.auth.next.status = auth::ExchangeResult::Status::Unavailable;
    h.bot->handle(private_message("/start " + kCode));
    CHECK(!h.store.find_link(kUser).has_value());
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kUnavailable));
}

TEST(start_with_garbage_code_does_not_call_auth) {
    Harness h;
    h.bot->handle(private_message("/start not a code"));
    CHECK(h.auth.calls.empty());
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kBadCode));
}

TEST(start_without_code_gives_instructions) {
    Harness h;
    h.bot->handle(private_message("/start"));
    CHECK(h.auth.calls.empty());
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kStartWithoutCode));
}

TEST(help_replies_with_help) {
    Harness h;
    h.bot->handle(private_message("/help"));
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kHelp));
}

TEST(group_chat_is_ignored_silently) {
    Harness h;
    auto u = private_message("/start " + kCode);
    u.chat_type = "group";
    u.chat_id = -100;
    h.bot->handle(u);
    CHECK(h.tg.sent.empty());
    CHECK(h.auth.calls.empty());
}

TEST(non_message_update_is_ignored) {
    Harness h;
    telegram::Update u;
    u.update_id = 5;
    h.bot->handle(u);
    CHECK(h.tg.sent.empty());
}

// Кнопок бот пока не шлёт, но на нажатие (старой кнопки, чужого клиента)
// отвечает — иначе у пользователя крутятся часы.
TEST(callback_is_always_answered) {
    Harness h;
    telegram::Update u;
    u.update_id = 6;
    u.has_callback = true;
    u.callback_id = "cb-1";
    u.callback_data = "123:x";
    u.chat_id = u.from_id = kUser;
    u.chat_type = "private";
    h.bot->handle(u);
    REQUIRE(h.tg.answers.size() == 1u);
    CHECK_EQ(h.tg.answers[0].callback_id, std::string("cb-1"));
    CHECK(h.tg.sent.empty());
    CHECK(h.tg.edits.empty());
}

TEST(allowlist_blocks_strangers_and_lets_owner_in) {
    Harness h;
    h.config.allowed_user_ids = {kUser};
    h.rebuild();

    h.bot->handle(private_message("/help", 42));
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kClosedBeta));

    h.auth.next = ok_exchange();
    h.bot->handle(private_message("/start " + kCode, 42));
    CHECK(h.auth.calls.empty());

    h.bot->handle(private_message("/help", kUser));
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kHelp));
}

namespace {

// get_updates отдаёт заранее заданные пачки, а когда они кончились —
// поднимает stop, чтобы run_poll_loop вышел. send_message в чат kPoisonChat
// бросает — имитация апдейта, на котором обработка падает.
constexpr std::int64_t kPoisonChat = 666;

class ScriptedTelegram final : public telegram::TelegramApi {
public:
    explicit ScriptedTelegram(std::atomic<bool>& stop) : stop_(stop) {}

    std::vector<telegram::Update> get_updates(std::int64_t offset, int) override {
        offsets_seen.push_back(offset);
        if (batches.empty()) {
            stop_.store(true);
            return {};
        }
        auto batch = batches.front();
        batches.erase(batches.begin());
        return batch;
    }
    std::int64_t send_message(std::int64_t chat_id, const std::string& text, const telegram::Keyboard&) override {
        if (chat_id == kPoisonChat) throw std::runtime_error("send failed");
        sent.emplace_back(chat_id, text);
        return static_cast<std::int64_t>(sent.size());
    }
    void edit_message(std::int64_t, std::int64_t, const std::string&, const telegram::Keyboard&) override {}
    void answer_callback(const std::string&, const std::string&, bool) override {}
    void set_my_commands(const std::vector<telegram::BotCommand>&) override {}

    std::vector<std::vector<telegram::Update>> batches;
    std::vector<std::int64_t> offsets_seen;
    std::vector<std::pair<std::int64_t, std::string>> sent;

private:
    std::atomic<bool>& stop_;
};

} // namespace

TEST(poll_loop_advances_offset_and_skips_failing_update) {
    std::atomic<bool> stop{false};
    ScriptedTelegram tg(stop);
    FakeAuth auth;
    FakeReports reports;
    FakeWallet wallet;
    FakeStore store;
    store.offset = 10;
    bot::Bot b(tg, auth, reports, wallet, store, bot::Config{});

    auto help = private_message("/help");
    help.update_id = 10;
    auto poison = private_message("/help", kPoisonChat);
    poison.update_id = 11;
    auto help2 = private_message("/help");
    help2.update_id = 12;
    tg.batches = {{help, poison}, {help2}};

    bot::run_poll_loop(tg, store, b, stop, 1);

    // Первый вызов — с offset из базы, дальше — последний update_id + 1.
    REQUIRE(tg.offsets_seen.size() == 3u);
    CHECK_EQ(tg.offsets_seen[0], static_cast<std::int64_t>(10));
    CHECK_EQ(tg.offsets_seen[1], static_cast<std::int64_t>(12));
    CHECK_EQ(tg.offsets_seen[2], static_cast<std::int64_t>(13));
    CHECK_EQ(store.offset, static_cast<std::int64_t>(13));
    // «Ядовитый» апдейт пропущен, соседние обработаны.
    CHECK_EQ(tg.sent.size(), 2u);
}

TEST(free_text_depends_on_link_state) {
    Harness h;
    h.bot->handle(private_message("350 продукты"));
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kNotLinked));
    h.bot->handle(private_message("привет"));
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kNotLinked));

    h.auth.next = ok_exchange();
    h.bot->handle(private_message("/start " + kCode));
    // Не трата — справочник счетов не тянется.
    h.bot->handle(private_message("привет"));
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kUnknown));
    CHECK(h.reports.calls.empty());
}

// --- Трата: разбор, resolver, предпросмотр (шаг 6, подшаг 2) ---

namespace {

telegram::Update expense_message(const std::string& text, std::int64_t update_id) {
    auto u = private_message(text);
    u.update_id = update_id;
    return u;
}

// Нажатие кнопки в сообщении message_id (FakeTelegram нумерует с 100).
telegram::Update press(const std::string& data, std::int64_t message_id = 100, std::int64_t from = kUser) {
    telegram::Update u;
    u.update_id = 9000;
    u.has_callback = true;
    u.callback_id = "cb";
    u.callback_data = data;
    u.chat_id = from;
    u.chat_type = "private";
    u.from_id = from;
    u.message_id = message_id;
    return u;
}

// "Кафе=7:c:0|Другая…=7:cp:0|..." — все кнопки клавиатуры по порядку.
std::string buttons(const telegram::Keyboard& kb) {
    std::string out;
    for (const auto& row : kb) {
        for (const auto& b : row) out += (out.empty() ? "" : "|") + b.text + "=" + b.data;
    }
    return out;
}

bool contains(const std::string& haystack, const std::string& needle) {
    bool found = haystack.find(needle) != std::string::npos;
    if (!found) std::cerr << "    не найдено «" << needle << "» в:\n" << haystack << "\n";
    return found;
}

json with_category_count(int n) {
    json a = wallets_json();
    for (int i = 0; i < n; ++i) {
        char name[16];
        std::snprintf(name, sizeof(name), "Кат %02d", i);
        a["accounts"].push_back({{"uuid", "k-" + std::to_string(i)}, {"name", name}, {"kind", "category"},
                                 {"system_kind", 0}, {"iso_code", ""}, {"symbol", ""}, {"precision", ""}});
    }
    return a;
}

} // namespace

TEST(expense_card_when_everything_resolved) {
    Harness h;
    h.link("w-1");
    h.reports.routes = {{"/api/reports/accounts", accounts_json()}};
    h.bot->handle(expense_message("350 продукты // молоко", 5));

    REQUIRE(h.reports.calls.size() == 1u);
    CHECK_EQ(h.reports.calls[0].first, std::string("/api/reports/accounts"));
    CHECK(contains(h.last_reply(), "Понял так: 350,00\xC2\xA0₽ · Продукты · Тинькофф · сегодня — молоко"));
    CHECK(contains(h.last_reply(), card::kConfirm));
    // Кошелёк по умолчанию уже есть — «★» не предлагается.
    CHECK_EQ(buttons(h.tg.keyboards.back()),
             std::string("✓ Записать=5:ok|Категория…=5:ce|Кошелёк…=5:we|✕ Не записывать=5:x"));

    // Кошелёк выбран по валюте — это видно в карточке.
    h.bot->handle(expense_message("5 $ кафе и рестораны вчера", 6));
    CHECK(contains(h.last_reply(), "5,00\xC2\xA0$ · Кафе и рестораны · Revolut (по валюте) · вчера"));

    h.bot->handle(expense_message("1 кафе 10.09", 7));
    CHECK(contains(h.last_reply(), "· 10.09"));
    h.bot->handle(expense_message("1 кафе 15.03.2025", 8));
    CHECK(contains(h.last_reply(), "· 15.03.2025"));
}

TEST(expense_asks_category_then_wallet_then_card) {
    Harness h;
    h.link(); // кошелька по умолчанию нет
    h.reports.routes = {{"/api/reports/accounts", accounts_json()}};
    h.bot->handle(expense_message("350 каф", 7));

    CHECK(contains(h.last_reply(), "350 · категория? · кошелёк? · сегодня"));
    CHECK(contains(h.last_reply(), "Категория «каф» — какая именно?"));
    CHECK_EQ(buttons(h.tg.keyboards.back()),
             std::string("Кафе=7:c:0|Кафе и рестораны=7:c:1|Другая…=7:cp:0|✕ Не записывать=7:x"));

    h.bot->handle(press("7:c:1"));
    REQUIRE(h.tg.edits.size() == 1u);
    CHECK_EQ(h.tg.edits[0].message_id, static_cast<std::int64_t>(100));
    CHECK(contains(h.tg.edits[0].text, "· Кафе и рестораны · кошелёк?"));
    CHECK(contains(h.tg.edits[0].text, "Какой кошелёк?"));
    CHECK_EQ(buttons(h.tg.edits[0].keyboard), std::string("Тинькофф · ₽=7:w:0|Revolut · $=7:w:1|✕ Не записывать=7:x"));
    REQUIRE(h.tg.answers.size() == 1u);
    CHECK(h.tg.answers[0].text.empty());

    h.bot->handle(press("7:w:1"));
    CHECK(contains(h.tg.edits.back().text, "350,00\xC2\xA0$ · Кафе и рестораны · Revolut · сегодня"));
    CHECK_EQ(buttons(h.tg.edits.back().keyboard),
             std::string("✓ Записать=7:ok|Категория…=7:ce|Кошелёк…=7:we|★ Сделать кошелёк основным=7:wd|✕ Не записывать=7:x"));

    h.bot->handle(press("7:wd"));
    CHECK_EQ(h.store.links.at(kUser).default_wallet_uuid, std::string("w-2"));
    CHECK_EQ(h.tg.answers.back().text, std::string("Кошелёк по умолчанию: Revolut."));
    CHECK(h.tg.edits.back().keyboard.size() == 3u); // без «★»

    h.bot->handle(press("7:x"));
    CHECK_EQ(h.tg.edits.back().text,
             std::string("✕ Не записано: 350,00\xC2\xA0$ · Кафе и рестораны · Revolut · сегодня"));
    CHECK(h.tg.edits.back().keyboard.empty());

    // Черновика больше нет.
    h.bot->handle(press("7:ce"));
    CHECK_EQ(h.tg.answers.back().text, std::string(bot::texts::kDraftStale));
    CHECK_EQ(h.tg.edits.back().text, std::string(bot::texts::kDraftStale));
    // На каждое нажатие — ровно один ответ.
    CHECK_EQ(h.tg.answers.size(), 5u);
}

TEST(expense_category_pages) {
    Harness h;
    h.link("w-1");
    h.reports.routes = {{"/api/reports/accounts", with_category_count(20)}};
    h.bot->handle(expense_message("350", 3));
    CHECK(contains(h.last_reply(), "Какая категория?"));
    // Первые 6 кандидатов + «Другая…» + ✕.
    CHECK(contains(buttons(h.tg.keyboards.back()), "Кат 05=3:c:5|Другая…=3:cp:0|✕"));

    h.bot->handle(press("3:cp:0"));
    CHECK(contains(h.tg.edits.back().text, "Стр. 1 из 3."));
    CHECK(contains(buttons(h.tg.edits.back().keyboard), "Кат 07=3:c:7|Ещё ›=3:cp:1|✕"));
    CHECK(buttons(h.tg.edits.back().keyboard).find("Назад") == std::string::npos);

    h.bot->handle(press("3:cp:99")); // за последней — последняя
    CHECK(contains(h.tg.edits.back().text, "Стр. 3 из 3."));
    std::string last = buttons(h.tg.edits.back().keyboard);
    CHECK(contains(last, "Кат 16=3:c:16|Кат 17=3:c:17|Кат 18=3:c:18|Кат 19=3:c:19|‹ Назад=3:cp:1|✕"));
    CHECK(last.find("Ещё") == std::string::npos);

    h.bot->handle(press("3:c:17"));
    CHECK(contains(h.tg.edits.back().text, "· Кат 17 · Тинькофф ·"));
    CHECK(contains(h.tg.edits.back().text, card::kConfirm));
}

TEST(expense_unknown_category_shows_all) {
    Harness h;
    h.link("w-1");
    h.reports.routes = {{"/api/reports/accounts", accounts_json()}};
    h.bot->handle(expense_message("350 шаурма у метро", 4));
    CHECK(contains(h.last_reply(), "Нет категории «шаурма». Выберите:"));
    CHECK_EQ(buttons(h.tg.keyboards.back()),
             std::string("Кафе=4:c:0|Кафе и рестораны=4:c:1|Продукты=4:c:2|✕ Не записывать=4:x"));
    CHECK(contains(h.last_reply(), "— у метро"));
}

TEST(expense_currency_mismatch_offers_force) {
    Harness h;
    h.link();
    h.reports.routes = {{"/api/reports/accounts", accounts_json()}};
    h.bot->handle(expense_message("12 € кафе @revolut", 9));
    CHECK(contains(h.last_reply(), "Сумма в EUR, а кошелёк «Revolut» — в USD. Кошельков в EUR нет, конвертации тоже."));
    CHECK_EQ(buttons(h.tg.keyboards.back()), std::string("Всё равно в «Revolut»=9:w:1|✕ Не записывать=9:x"));
    h.bot->handle(press("9:w:1"));
    CHECK(contains(h.tg.edits.back().text, "12,00\xC2\xA0$ · Кафе · Revolut · сегодня"));
}

TEST(expense_wallet_change_from_card) {
    Harness h;
    h.link("w-1");
    json acc = accounts_json();
    acc["accounts"].push_back({{"uuid", "w-3"}, {"name", "Иены"}, {"kind", "wallet"}, {"system_kind", 0},
                               {"iso_code", "JPY"}, {"symbol", "¥"}, {"precision", "0"}});
    h.reports.routes = {{"/api/reports/accounts", acc}};

    // Валюта в сообщении: кошелёк другой валюты с карточки — отказ окном.
    h.bot->handle(expense_message("12 $ кафе", 10));
    CHECK(contains(h.last_reply(), "Revolut (по валюте)"));
    h.bot->handle(press("10:we"));
    CHECK_EQ(buttons(h.tg.edits.back().keyboard),
             std::string("Тинькофф · ₽=10:w:0|Revolut · $=10:w:1|Иены · ¥=10:w:2|✕ Не записывать=10:x"));
    std::size_t edits = h.tg.edits.size();
    h.bot->handle(press("10:w:0"));
    CHECK_EQ(h.tg.edits.size(), edits); // карточка не изменилась
    CHECK(h.tg.answers.back().alert);
    CHECK(contains(h.tg.answers.back().text, "Сумма в USD, а кошелёк «Тинькофф» — в RUB. Конвертации нет."));

    // Без валюты в сообщении — валюта просто становится валютой кошелька.
    h.bot->handle(expense_message("10,5 кафе", 11));
    h.bot->handle(press("11:we", 101));
    h.bot->handle(press("11:w:1", 101));
    CHECK_EQ(h.tg.edits.back().message_id, static_cast<std::int64_t>(101));
    CHECK(contains(h.tg.edits.back().text, "10,50\xC2\xA0$ · Кафе · Revolut ·"));

    // В иенах дробной суммы нет.
    h.bot->handle(press("11:we", 101));
    h.bot->handle(press("11:w:2", 101));
    CHECK(h.tg.answers.back().alert);
    CHECK_EQ(h.tg.answers.back().text, std::string("В кошельке «Иены» (JPY) — только целые суммы."));

    // «Категория…» — все категории.
    h.bot->handle(press("11:ce", 101));
    CHECK(contains(buttons(h.tg.edits.back().keyboard), "Продукты=11:c:2"));
    h.bot->handle(press("11:c:2", 101));
    CHECK(contains(h.tg.edits.back().text, "· Продукты · Revolut ·"));
}

TEST(callback_rejects_foreign_bad_and_stale) {
    Harness h;
    h.link("w-1");
    h.reports.routes = {{"/api/reports/accounts", accounts_json()}};
    h.bot->handle(expense_message("350 кафе", 12));
    std::size_t edits = h.tg.edits.size();

    h.bot->handle(press("12:x", 100, 555)); // чужой пользователь
    h.bot->handle(press("мусор"));
    h.bot->handle(press("12:c:99")); // индекс за границей
    h.bot->handle(press("12:c:1:2"));
    auto group = press("12:x");
    group.chat_type = "group";
    h.bot->handle(group);
    CHECK_EQ(h.tg.edits.size(), edits);
    CHECK_EQ(h.tg.answers.size(), 5u);
    for (const auto& a : h.tg.answers) CHECK(!a.alert);

    // Черновик жив — ✕ срабатывает.
    h.bot->handle(press("12:x"));
    CHECK(contains(h.tg.edits.back().text, "✕ Не записано"));

    // Закрытое тестирование — окно.
    h.config.allowed_user_ids = {kUser};
    h.rebuild();
    h.bot->handle(press("12:x", 100, 42));
    CHECK(h.tg.answers.back().alert);
    CHECK_EQ(h.tg.answers.back().text, std::string(bot::texts::kClosedBeta));
}

TEST(callback_stale_after_ttl_and_relink) {
    Harness h;
    h.link("w-1");
    h.reports.routes = {{"/api/reports/accounts", accounts_json()}};
    h.bot->handle(expense_message("350 кафе", 13));
    h.now += drafts::kTtlSecs;
    h.bot->handle(press("13:ce"));
    CHECK_EQ(h.tg.answers.back().text, std::string(bot::texts::kDraftStale));

    // Чат переподключили к другому пользователю кошелька — справочник в
    // черновике чужой.
    h.bot->handle(expense_message("350 кафе", 14));
    h.auth.next = ok_exchange("user-2");
    h.bot->handle(private_message("/start " + kCode));
    h.bot->handle(press("14:ce"));
    CHECK_EQ(h.tg.answers.back().text, std::string(bot::texts::kDraftStale));
}

TEST(callback_double_click_and_redelivery) {
    Harness h;
    h.link();
    h.reports.routes = {{"/api/reports/accounts", accounts_json()}};
    h.bot->handle(expense_message("350 каф", 15));
    h.bot->handle(press("15:c:0"));
    h.bot->handle(press("15:c:0")); // тот же клик ещё раз — та же правка
    CHECK_EQ(h.tg.answers.size(), 2u);
    CHECK_EQ(h.tg.edits[0].text, h.tg.edits[1].text);

    // Повторная доставка того же апдейта — тот же id черновика в кнопках.
    h.bot->handle(expense_message("350 каф", 15));
    CHECK(contains(buttons(h.tg.keyboards.back()), "=15:c:0"));
}

TEST(expense_rejects_before_card) {
    Harness h;
    h.link("w-1");
    h.reports.routes = {{"/api/reports/accounts", accounts_json()}};

    h.bot->handle(private_message("12 евро кафе"));
    CHECK_EQ(h.last_reply(), std::string("Нет кошелька в EUR — конвертации нет. Кошельки — /wallets"));

    h.bot->handle(private_message("10,555 кафе"));
    CHECK_EQ(h.last_reply(), std::string("В кошельке «Тинькофф» (RUB) — не больше 2 знаков после запятой."));

    h.bot->handle(private_message("1 кафе 31.02"));
    CHECK(h.last_reply().find("Нет такой даты") != std::string::npos);
    h.bot->handle(private_message("0 кафе"));
    CHECK(h.last_reply().find("больше нуля") != std::string::npos);
    CHECK(contains(metrics::render(), "tg_parse_fail_total{reason=\"zero_amount\"}"));
    CHECK(contains(metrics::render(), "tg_expense_total{result=\"rejected\"}"));

    h.reports.routes = {{"/api/reports/accounts", json::parse(R"({"accounts": []})")}};
    h.bot->handle(private_message("/categories")); // свежий справочник — уже пустой
    h.bot->handle(private_message("350 кафе"));
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kNoWallets));
}

TEST(accounts_cache_ttl_and_invalidation) {
    Harness h;
    h.link("w-1");
    h.reports.routes = {{"/api/reports/accounts", accounts_json()}};
    const std::string kAccounts = "/api/reports/accounts";

    h.bot->handle(private_message("350 кафе"));
    h.bot->handle(private_message("100 продукты"));
    h.bot->handle(private_message("/default"));
    CHECK_EQ(count_calls(h.reports, kAccounts), 1u); // трата, трата, /default — из кеша

    h.now += bot::kAccountsTtlSecs + 1;
    h.bot->handle(private_message("350 кафе"));
    CHECK_EQ(count_calls(h.reports, kAccounts), 2u);

    // /categories — всегда свежий справочник, и он же обновляет кеш.
    h.bot->handle(private_message("/categories"));
    CHECK_EQ(count_calls(h.reports, kAccounts), 3u);
    h.bot->handle(private_message("350 кафе"));
    CHECK_EQ(count_calls(h.reports, kAccounts), 3u);

    // /unlink выбрасывает запись: после переподключения — новый запрос.
    h.bot->handle(private_message("/unlink"));
    h.link("w-1");
    h.bot->handle(private_message("350 кафе"));
    CHECK_EQ(count_calls(h.reports, kAccounts), 4u);

    // /start (в том числе другим пользователем кошелька) — тоже.
    h.auth.next = ok_exchange("user-2");
    h.bot->handle(private_message("/start " + kCode));
    h.bot->handle(private_message("350 кафе"));
    CHECK_EQ(count_calls(h.reports, kAccounts), 5u);
}

// --- Команды чтения (шаг 5) ---

TEST(read_commands_require_link) {
    Harness h;
    for (const char* cmd : {"/wallets", "/categories", "/last", "/default", "/tz", "/unlink"}) {
        h.bot->handle(private_message(cmd));
        CHECK_EQ(h.last_reply(), std::string(bot::texts::kNotLinked));
    }
    CHECK(h.reports.calls.empty());
    CHECK(h.auth.token_calls.empty());
}

TEST(wallets_takes_token_and_lists_balances) {
    Harness h;
    h.link("w-2");
    h.reports.routes = {
        {"/api/reports/accounts", wallets_json()},
        {"/api/reports/balance", json::parse(R"({"accounts": [
            {"account_uuid": "w-1", "balance": "12345.6"},
            {"account_uuid": "w-2", "balance": "-5"}
        ], "total_eq": "0", "incomplete": false, "eq_currency_uuid": "c-usd"})")},
    };
    h.bot->handle(private_message("/wallets"));

    // Кеша не было — один токен у google-auth, по tg_user_id.
    REQUIRE(h.auth.token_calls.size() == 1u);
    CHECK_EQ(h.auth.token_calls[0], kUser);
    // Оба запроса — с полученным токеном; баланс «на завтра» в поясе
    // пользователя (21.09 → date=2026-09-22), eq — валюта кошелька по умолчанию.
    // Третий — необязательная строка долгов (change telegram-debts); маршрута
    // у фейка нет, отчёт «упал», кошельки от этого не страдают.
    REQUIRE(h.reports.calls.size() == 3u);
    CHECK_EQ(h.reports.calls[1].second, std::string("access-1"));
    CHECK_EQ(h.reports.calls[1].first, std::string("/api/reports/balance?date=2026-09-22&eq_currency=USD"));
    CHECK_EQ(h.reports.calls[2].first, std::string("/api/reports/debts?from=2026-09-21T00:00:00&to=2026-09-21T23:59:59&eq_currency=USD"));

    std::string out = h.last_reply();
    CHECK(out.find("• Тинькофф — 12\xE2\x80\xAF" "345,60\xC2\xA0₽") != std::string::npos);
    CHECK(out.find("★ Revolut — \xE2\x88\x92" "5,00\xC2\xA0$") != std::string::npos);
    CHECK(out.find("/default") == std::string::npos); // кошелёк по умолчанию уже выбран

    // Второй вызов в пределах жизни токена — из кеша.
    h.bot->handle(private_message("/wallets"));
    CHECK_EQ(h.auth.token_calls.size(), 1u);
}

// Связку удалили в google-auth (веб «Отключить») — 404 на выпуск токена.
TEST(unlinked_in_google_auth_removes_settings_and_explains) {
    Harness h;
    h.link();
    h.auth.token_status = auth::TokenResult::Status::NotLinked;
    h.bot->handle(private_message("/wallets"));
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kRevoked));
    CHECK(!h.store.find_link(kUser).has_value());
    CHECK(h.reports.calls.empty());
}

TEST(auth_unavailable_keeps_settings) {
    Harness h;
    h.link();
    h.auth.token_status = auth::TokenResult::Status::Unavailable;
    h.bot->handle(private_message("/categories"));
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kUnavailable));
    CHECK(h.store.find_link(kUser).has_value());
}

TEST(report_401_takes_new_token_once_and_retries) {
    Harness h;
    h.link();
    h.reports.routes = {{"/api/reports/accounts", json::parse(R"({"accounts": []})")}};
    h.reports.unauthorized_tokens = {"access-1"}; // первый выданный токен «не принят»
    h.bot->handle(private_message("/categories"));
    CHECK_EQ(h.auth.token_calls.size(), 2u);
    CHECK(h.store.find_link(kUser).has_value());
    REQUIRE(h.reports.calls.size() == 2u);
    CHECK_EQ(h.reports.calls[1].second, std::string("access-2"));
    CHECK(h.last_reply().find("Категорий пока нет") != std::string::npos);
}

TEST(report_401_twice_gives_up_without_loop) {
    Harness h;
    h.link();
    h.reports.routes = {{"/api/reports/accounts", json::parse(R"({"accounts": []})")}};
    h.reports.unauthorized_tokens = {"access-1", "access-2", "access-3"};
    h.bot->handle(private_message("/categories"));
    CHECK_EQ(h.auth.token_calls.size(), 2u); // ровно один повтор
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kUnavailable));
}

TEST(categories_skip_system_ones) {
    Harness h;
    h.link();
    h.reports.routes = {{"/api/reports/accounts", json::parse(R"({"accounts": [
        {"uuid": "c-1", "name": "Продукты", "kind": "category", "system_kind": 0},
        {"uuid": "c-2", "name": "Transfer", "kind": "category", "system_kind": 1},
        {"uuid": "c-3", "name": "Кафе", "kind": "category", "system_kind": 0}
    ]})")}};
    h.bot->handle(private_message("/categories"));
    std::string out = h.last_reply();
    CHECK(out.find("Категории (2)") != std::string::npos);
    CHECK(out.find("• Продукты") != std::string::npos);
    CHECK(out.find("Transfer") == std::string::npos);
}

TEST(last_formats_expense_income_transfer_and_limits) {
    Harness h;
    h.link();
    h.reports.routes = {
        {"/api/reports/accounts", wallets_json()},
        {"/api/reports/operations", json::parse(R"({"operations": [
            {"date": "2026-09-21T09:00:00", "kind": "expense", "amount": "350.00", "symbol": "₽", "precision": "2",
             "category_name": "Продукты", "wallet_name": "Тинькофф", "comment": "обед"},
            {"date": "2026-09-20T12:00:00", "kind": "income", "amount": "1000", "symbol": "₽", "precision": "2",
             "category_name": "Зарплата", "wallet_name": "Тинькофф", "comment": ""},
            {"date": "2026-09-19T12:00:00", "kind": "transfer", "amount": "50", "symbol": "$", "precision": "2",
             "from_name": "Revolut", "to_name": "Тинькофф", "comment": ""}
        ], "has_more": true})")},
    };
    h.bot->handle(private_message("/last 3"));
    REQUIRE(h.reports.calls.size() == 2u);
    CHECK(h.reports.calls[1].first.find("limit=3") != std::string::npos);
    CHECK(h.reports.calls[1].first.find("to=2026-09-22T00:00:00") != std::string::npos);
    std::string out = h.last_reply();
    CHECK(out.find("21.09  \xE2\x88\x92" "350,00\xC2\xA0₽  Продукты · Тинькофф — обед") != std::string::npos);
    CHECK(out.find("20.09  1\xE2\x80\xAF" "000,00\xC2\xA0₽  Зарплата → Тинькофф") != std::string::npos);
    CHECK(out.find("19.09  50,00\xC2\xA0$  Revolut → Тинькофф") != std::string::npos);

    h.bot->handle(private_message("/last abc"));
    CHECK(h.last_reply().find("Использование") != std::string::npos);
}

TEST(default_sets_by_prefix_and_reports_ambiguity) {
    Harness h;
    h.link();
    json three = wallets_json();
    three["accounts"].push_back({{"uuid", "w-3"}, {"name", "Тинькофф Black"}, {"kind", "wallet"}, {"iso_code", "RUB"},
                                 {"symbol", "₽"}, {"precision", "2"}});
    h.reports.routes = {{"/api/reports/accounts", three}};

    h.bot->handle(private_message("/default REV"));
    CHECK_EQ(h.store.links.at(kUser).default_wallet_uuid, std::string("w-2"));
    CHECK(h.last_reply().find("Revolut") != std::string::npos);

    // "тинькофф" — точное совпадение побеждает префикс "Тинькофф Black".
    h.bot->handle(private_message("/default ТИНЬКОФФ"));
    CHECK_EQ(h.store.links.at(kUser).default_wallet_uuid, std::string("w-1"));

    h.bot->handle(private_message("/default тин"));
    CHECK(h.last_reply().find("Подходит несколько") != std::string::npos);
    CHECK_EQ(h.store.links.at(kUser).default_wallet_uuid, std::string("w-1")); // не изменился

    h.bot->handle(private_message("/default сбер"));
    CHECK(h.last_reply().find("Нет кошелька «сбер»") != std::string::npos);
}

// change debts: долговой кошелёк (counterparty_uuid не null) бот не видит —
// ни в /wallets, ни в /default, ни при выборе кошелька траты; сохранённый
// кошелёк по умолчанию, ставший долговым, — как удалённый.
namespace {

json accounts_with_debt_json() {
    json a = accounts_json();
    a["accounts"].push_back({{"uuid", "w-debt"}, {"name", "Вася · USD"}, {"kind", "wallet"}, {"system_kind", 0},
                             {"iso_code", "USD"}, {"symbol", "$"}, {"precision", "2"},
                             {"counterparty_uuid", "cp-vasya"}});
    return a;
}

} // namespace

TEST(debt_wallet_hidden_from_wallets_default_and_expense) {
    Harness h;
    h.link("w-debt"); // кошелёк по умолчанию сохранён до того, как стал долговым
    h.reports.routes = {
        {"/api/reports/accounts", accounts_with_debt_json()},
        {"/api/reports/balance", json::parse(R"({"accounts": [
            {"account_uuid": "w-1", "balance": "100"},
            {"account_uuid": "w-2", "balance": "5"},
            {"account_uuid": "w-debt", "balance": "1000"}
        ], "total_eq": "0", "incomplete": false, "eq_currency_uuid": "c-usd"})")},
    };

    h.bot->handle(private_message("/wallets"));
    std::string out = h.last_reply();
    CHECK(out.find("Тинькофф") != std::string::npos);
    CHECK(out.find("Вася") == std::string::npos);
    // Долговой «по умолчанию» не отмечен; подсказки /default нет — так же, как
    // при удалённом кошельке по умолчанию (подсказка — только при пустом).
    CHECK(out.find("★") == std::string::npos);

    h.bot->handle(private_message("/default"));
    CHECK(h.last_reply().find("не выбран") != std::string::npos);
    CHECK(h.last_reply().find("Вася") == std::string::npos);
    h.bot->handle(private_message("/default вася"));
    CHECK(h.last_reply().find("Нет кошелька «вася»") != std::string::npos);
    CHECK_EQ(h.store.links.at(kUser).default_wallet_uuid, std::string("w-debt")); // не перезаписан

    // Трата без кошелька: сохранённый долговой — как не заданный, спрашиваем
    // среди обычных.
    h.bot->handle(expense_message("350 продукты", 41));
    CHECK(contains(h.last_reply(), "Какой кошелёк?"));
    CHECK_EQ(buttons(h.tg.keyboards.back()),
             std::string("Тинькофф · ₽=41:w:0|Revolut · $=41:w:1|✕ Не записывать=41:x"));
}

TEST(tz_validates_and_saves) {
    Harness h;
    h.link();
    h.bot->handle(private_message("/tz Asia/Tbilisi"));
    CHECK_EQ(h.store.links.at(kUser).tz, std::string("Asia/Tbilisi"));
    // Часы Harness: 2026-09-21 14:13 UTC → Тбилиси UTC+4.
    CHECK_EQ(h.last_reply(), std::string("Часовой пояс: Asia/Tbilisi. Сейчас там 21.09, 18:13."));

    h.bot->handle(private_message("/tz Mars/Olympus"));
    CHECK(h.last_reply().find("Не знаю пояса") != std::string::npos);
    CHECK_EQ(h.store.links.at(kUser).tz, std::string("Asia/Tbilisi"));

    h.bot->handle(private_message("/tz ../../etc/passwd"));
    CHECK_EQ(h.store.links.at(kUser).tz, std::string("Asia/Tbilisi"));

    h.bot->handle(private_message("/tz"));
    CHECK(h.last_reply().find("Часовой пояс: Asia/Tbilisi") != std::string::npos);
}

TEST(unlink_deletes_link_in_google_auth_and_settings) {
    Harness h;
    h.link();
    h.bot->handle(private_message("/unlink"));
    REQUIRE(h.auth.unlinks.size() == 1u);
    CHECK_EQ(h.auth.unlinks[0], kUser);
    CHECK(!h.store.find_link(kUser).has_value());
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kUnlinked));
}

// google-auth недоступен — не делаем вид, что отключили: связка там жива,
// бот продолжил бы получать токены.
TEST(unlink_when_auth_unavailable_keeps_settings) {
    Harness h;
    h.link();
    h.auth.unlink_ok = false;
    h.bot->handle(private_message("/unlink"));
    CHECK(h.store.find_link(kUser).has_value());
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kUnavailable));
}

// --- Запись (шаг 6, подшаг 5) ---

namespace {

wallet::PushResult push_result(wallet::PushResult::Status status) {
    wallet::PushResult r;
    r.status = status;
    r.http_status = status == wallet::PushResult::Status::Ok ? 200 : 0;
    r.seq = 7;
    return r;
}

json without_category(const std::string& uuid) {
    json a = accounts_json();
    json out = json::array();
    for (const auto& row : a["accounts"]) {
        if (row["uuid"] != uuid) out.push_back(row);
    }
    a["accounts"] = out;
    return a;
}

} // namespace

TEST(save_writes_expense_and_keeps_done_draft) {
    Harness h;
    h.link("w-1");
    h.reports.routes = {{"/api/reports/accounts", accounts_json()}};
    h.wallet.next = push_result(wallet::PushResult::Status::Ok);
    h.bot->handle(expense_message("350,5 продукты // молоко", 20));
    h.bot->handle(press("20:ok"));

    REQUIRE(h.wallet.calls.size() == 1u);
    const wallet::Expense& e = h.wallet.calls[0].first;
    CHECK_EQ(h.wallet.calls[0].second, std::string("access-1"));
    CHECK_EQ(e.wallet_uuid, std::string("w-1"));
    CHECK_EQ(e.category_uuid, std::string("c-3"));
    CHECK_EQ(e.amount, std::string("350.5"));
    CHECK_EQ(e.comment, std::string("молоко"));
    CHECK(contains(e.date, "2026-09-21 17:13")); // «сейчас» в поясе пользователя (Москва)
    CHECK(uuidgen::looks_valid(e.batch_id));
    CHECK(uuidgen::looks_valid(e.op_uuid));
    CHECK(e.batch_id != e.op_uuid);
    // Перед записью — свежий справочник: создание черновика + сверка.
    CHECK_EQ(count_calls(h.reports, "/api/reports/accounts"), 2u);

    CHECK_EQ(h.tg.edits.back().text, std::string("✓ Записано: 350,50\xC2\xA0₽ · Продукты · Тинькофф · сегодня — молоко"));
    CHECK(h.tg.edits.back().keyboard.empty());
    CHECK_EQ(h.tg.answers.back().text, std::string("Записано."));

    // Повторный клик — «уже записано», без второго push и без правки.
    std::size_t edits = h.tg.edits.size();
    h.bot->handle(press("20:ok"));
    h.bot->handle(press("20:ce"));
    CHECK_EQ(h.wallet.calls.size(), 1u);
    CHECK_EQ(h.tg.edits.size(), edits);
    CHECK_EQ(h.tg.answers.back().text, std::string("Уже записано."));
    // Метрики §3.4 (глобальные на процесс — проверяем, что ряды есть).
    std::string m = metrics::render();
    CHECK(contains(m, "tg_expense_total{result=\"resolved\"}"));
    CHECK(contains(m, "tg_expense_save_total{result=\"saved\"}"));
    CHECK(contains(m, "tg_expense_save_total{result=\"done\"}"));
    CHECK(contains(m, "tg_callbacks_total{result=\"saved\"}"));
}

TEST(save_batch_ids_are_stable_per_draft_and_distinct_otherwise) {
    auto batch_of = [](const std::string& bot_username, std::int64_t update_id) {
        Harness h;
        h.config.bot_username = bot_username;
        h.rebuild();
        h.link("w-1");
        h.reports.routes = {{"/api/reports/accounts", accounts_json()}};
        h.wallet.next = push_result(wallet::PushResult::Status::Unavailable);
        h.bot->handle(expense_message("350 кафе", update_id));
        h.bot->handle(press(std::to_string(update_id) + ":ok"));
        h.bot->handle(press(std::to_string(update_id) + ":ok")); // повтор после неясного исхода
        REQUIRE(h.wallet.calls.size() == 2u);
        CHECK_EQ(h.wallet.calls[0].first.batch_id, h.wallet.calls[1].first.batch_id);
        CHECK_EQ(h.wallet.calls[0].first.op_uuid, h.wallet.calls[1].first.op_uuid);
        return h.wallet.calls[0].first.batch_id;
    };
    std::string a = batch_of("WalletTransaction_bot", 30);
    CHECK_EQ(batch_of("WalletTransaction_bot", 30), a); // детерминированно, между запусками тоже
    CHECK(batch_of("WalletTransaction_bot", 31) != a);
    CHECK(batch_of("WalletTransaction_dev_bot", 30) != a); // dev- и prod-бот с одним update_id
}

TEST(save_unavailable_locks_draft_until_checked) {
    Harness h;
    h.link("w-1");
    h.reports.routes = {{"/api/reports/accounts", accounts_json()}};
    h.wallet.next = push_result(wallet::PushResult::Status::Unavailable);
    h.bot->handle(expense_message("350 кафе", 21));
    h.bot->handle(press("21:ok"));

    CHECK(contains(h.tg.edits.back().text, "возможно, трата уже записана"));
    CHECK_EQ(buttons(h.tg.edits.back().keyboard), std::string("✓ Проверить ещё раз=21:ok"));
    CHECK(h.tg.answers.back().alert);

    // Править нельзя — исход первой попытки неизвестен.
    std::size_t edits = h.tg.edits.size();
    h.bot->handle(press("21:ce"));
    h.bot->handle(press("21:x"));
    CHECK_EQ(h.tg.edits.size(), edits);
    CHECK_EQ(h.wallet.calls.size(), 1u);
    CHECK(h.tg.answers.back().alert);

    std::size_t accounts_calls = count_calls(h.reports, "/api/reports/accounts");
    h.wallet.next = push_result(wallet::PushResult::Status::Ok);
    h.bot->handle(press("21:ok"));
    CHECK_EQ(h.wallet.calls.size(), 2u);
    CHECK_EQ(count_calls(h.reports, "/api/reports/accounts"), accounts_calls); // без повторной сверки
    CHECK(contains(h.tg.edits.back().text, "✓ Записано: 350,00"));
}

TEST(save_already_exists_counts_as_saved) {
    Harness h;
    h.link("w-1");
    h.reports.routes = {{"/api/reports/accounts", accounts_json()}};
    h.wallet.next = push_result(wallet::PushResult::Status::AlreadyExists);
    h.bot->handle(expense_message("350 кафе", 23));
    h.bot->handle(press("23:ok"));
    CHECK(contains(h.tg.edits.back().text, "✓ Записано:"));
}

TEST(save_rechecks_accounts_and_asks_again_when_category_deleted) {
    Harness h;
    h.link("w-1");
    h.reports.routes = {{"/api/reports/accounts", accounts_json()}};
    h.wallet.next = push_result(wallet::PushResult::Status::Ok);
    h.bot->handle(expense_message("350 продукты", 24));

    // «Продукты» удалили на телефоне.
    h.reports.routes = {{"/api/reports/accounts", without_category("c-3")}};
    h.bot->handle(press("24:ok"));
    CHECK(h.wallet.calls.empty());
    CHECK(contains(h.tg.edits.back().text, "категория?"));
    CHECK_EQ(buttons(h.tg.edits.back().keyboard), std::string("Кафе=24:c:0|Кафе и рестораны=24:c:1|✕ Не записывать=24:x"));
    CHECK(h.tg.answers.back().alert);
    CHECK(contains(h.tg.answers.back().text, "удалили в приложении"));

    h.bot->handle(press("24:c:0"));
    h.bot->handle(press("24:ok"));
    REQUIRE(h.wallet.calls.size() == 1u);
    CHECK_EQ(h.wallet.calls[0].first.category_uuid, std::string("c-1"));
}

TEST(save_missing_reference_asks_again_and_drops_cache) {
    Harness h;
    h.link("w-1");
    h.reports.routes = {{"/api/reports/accounts", accounts_json()}};
    h.wallet.next = push_result(wallet::PushResult::Status::MissingReference);
    h.bot->handle(expense_message("350 кафе", 25));
    h.bot->handle(press("25:ok"));
    CHECK_EQ(h.wallet.calls.size(), 1u);
    // создание + сверка + свежий справочник после 409
    CHECK_EQ(count_calls(h.reports, "/api/reports/accounts"), 3u);
    CHECK(contains(h.tg.edits.back().text, "Какая категория?"));
    CHECK(h.tg.answers.back().alert);
}

TEST(save_reader_and_rejected_give_up) {
    Harness h;
    h.link("w-1");
    h.reports.routes = {{"/api/reports/accounts", accounts_json()}};

    h.wallet.next = push_result(wallet::PushResult::Status::Reader);
    h.bot->handle(expense_message("350 кафе", 26));
    h.bot->handle(press("26:ok"));
    CHECK(contains(h.tg.edits.back().text, "✕ Не записано: 350,00"));
    CHECK(contains(h.tg.edits.back().text, "роль «читатель»"));
    CHECK(h.tg.edits.back().keyboard.empty());
    h.bot->handle(press("26:ok"));
    CHECK_EQ(h.tg.answers.back().text, std::string(bot::texts::kDraftStale));

    h.wallet.next = push_result(wallet::PushResult::Status::Rejected);
    h.bot->handle(expense_message("350 кафе", 27));
    h.bot->handle(press("27:ok", 101));
    CHECK(contains(h.tg.edits.back().text, "ошибка сервиса, внесите трату в приложении"));
    CHECK_EQ(h.wallet.calls.size(), 2u);
}

TEST(save_retries_once_on_wallet_api_401) {
    Harness h;
    h.link("w-1");
    h.reports.routes = {{"/api/reports/accounts", accounts_json()}};
    h.wallet.next = push_result(wallet::PushResult::Status::Ok);
    h.wallet.unauthorized_tokens = {"access-1"};
    h.bot->handle(expense_message("350 кафе", 28));
    h.bot->handle(press("28:ok"));
    REQUIRE(h.wallet.calls.size() == 2u);
    CHECK_EQ(h.wallet.calls[1].second, std::string("access-2"));
    CHECK_EQ(h.wallet.calls[0].first.batch_id, h.wallet.calls[1].first.batch_id);
    CHECK(contains(h.tg.edits.back().text, "✓ Записано:"));
}


// --- Свободный текст через wallet-ai (шаг 4 org/docs/TODO_wallet_ai.md) ---

namespace {

class FakeAi final : public ai::AiApi {
public:
    struct Create {
        std::string token;
        json input;
        std::string key;
    };
    ai::CreateResult create_parse_expense(const std::string& token, const json& input,
                                          const std::string& key) override {
        creates.push_back({token, input, key});
        if (unauthorized_tokens.count(token) != 0) {
            ai::CreateResult r;
            r.status = ai::CreateResult::Status::Unauthorized;
            return r;
        }
        return create_next;
    }
    ai::JobResult get_job(const std::string& token, const std::string& job_id) override {
        gets.emplace_back(token, job_id);
        return job_next;
    }
    void cancel_job(const std::string&, const std::string& job_id) override { cancels.push_back(job_id); }
    std::optional<bool> enabled(const std::string&) override {
        ++enabled_calls;
        return enabled_value;
    }
    ai::CreateResult create_chat(const std::string& token, const json& input, const std::string& key) override {
        chat_creates.push_back({token, input, key});
        return chat_create_next;
    }
    ai::SettingsResult get_settings(const std::string&) override {
        ++settings_gets;
        return settings_next;
    }
    ai::SettingsResult put_settings(const std::string&, const json& body) override {
        settings_puts.push_back(body);
        if (put_results.empty()) return settings_next;
        ai::SettingsResult r = put_results.front();
        put_results.erase(put_results.begin());
        if (r.status == ai::SettingsResult::Status::Ok) settings_next = r; // GET дальше видит новый выбор
        return r;
    }

    // Чтение событий хода chat: сценарий по окнам; пусто — «потока нет» (404).
    ai::EventsResult get_events(const std::string&, const std::string&, std::int64_t after_id, int) override {
        events_after.push_back(after_id);
        if (events_script.empty()) {
            ai::EventsResult r;
            r.status = ai::EventsResult::Status::Disabled;
            return r;
        }
        ai::EventsResult r = events_script.front();
        events_script.erase(events_script.begin());
        return r;
    }
    static ai::EventsResult window(std::vector<ai::StreamEvent> events) {
        ai::EventsResult r;
        r.status = ai::EventsResult::Status::Ok;
        r.events = std::move(events);
        return r;
    }
    static ai::StreamEvent ev(std::int64_t id, const std::string& type, json data) { return {id, type, std::move(data)}; }
    std::vector<ai::EventsResult> events_script;
    std::vector<std::int64_t> events_after;

    std::vector<Create> chat_creates;
    ai::CreateResult chat_create_next = created("chat-1");
    int settings_gets = 0;
    std::vector<json> settings_puts;
    ai::SettingsResult settings_next;
    std::vector<ai::SettingsResult> put_results;

    std::vector<Create> creates;
    std::vector<std::pair<std::string, std::string>> gets;
    std::vector<std::string> cancels;
    ai::CreateResult create_next = created("job-1");
    ai::JobResult job_next;
    std::unordered_set<std::string> unauthorized_tokens;
    std::optional<bool> enabled_value = true;
    int enabled_calls = 0;

    static ai::CreateResult created(const std::string& id) {
        ai::CreateResult r;
        r.status = ai::CreateResult::Status::Created;
        r.job_id = id;
        return r;
    }
};

ai::JobResult job(ai::JobResult::Status status, json result = json::object(), const std::string& failure = "") {
    ai::JobResult r;
    r.status = status;
    r.result = std::move(result);
    r.failure = failure;
    return r;
}

json draft_result(const std::string& amount, const std::string& category, const std::string& wallet = "") {
    return {{"outcome", "draft"},
            {"expense",
             {{"amount", amount},
              {"fraction_digits", 0},
              {"currency_hint", ""},
              {"category", category},
              {"wallet", wallet},
              {"datetime", "2026-09-21 17:13:20"},
              {"comment", "с круассаном"}}},
            {"prompt_version", "expense-v2"}};
}

struct AiHarness : Harness {
    FakeAi ai;
    AiHarness() {
        link("w-1");
        reports.routes = {{"/api/reports/accounts", accounts_json()}};
        bot->enable_ai(&ai);
    }
};

} // namespace

TEST(ai_free_text_parsing_then_card_then_save) {
    AiHarness h;
    h.bot->handle(expense_message("кофе с круассаном 200", 30));

    REQUIRE(h.ai.creates.size() == 1u);
    const auto& c = h.ai.creates[0];
    CHECK_EQ(c.input["text"].get<std::string>(), std::string("кофе с круассаном 200"));
    CHECK_EQ(c.input["now"]["date"].get<std::string>(), std::string("2026-09-21")); // пояс пользователя — Москва
    CHECK_EQ(c.input["now"]["time"].get<std::string>(), std::string("17:13:20"));
    CHECK_EQ(c.input["default_wallet_uuid"].get<std::string>(), std::string("w-1"));
    CHECK_EQ(c.key, "tg:" + std::to_string(kUser) + ":30"); // повтор апдейта — то же задание
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kAiParsing));
    CHECK(h.bot->has_pending_ai());

    // Ещё думает — ничего не правим.
    h.ai.job_next = job(ai::JobResult::Status::Pending);
    h.bot->ai_tick();
    CHECK(h.tg.edits.empty());
    CHECK(h.bot->has_pending_ai());

    // Готово — «Разбираю…» (message_id 100) становится карточкой с пометкой.
    h.ai.job_next = job(ai::JobResult::Status::Done, draft_result("200", "Кафе"));
    h.bot->ai_tick();
    CHECK(!h.bot->has_pending_ai());
    REQUIRE(!h.tg.edits.empty());
    CHECK_EQ(h.tg.edits.back().message_id, 100);
    CHECK(contains(h.tg.edits.back().text,
                   "Понял из текста — проверьте перед записью: 200,00\xC2\xA0₽ · Кафе · Тинькофф · сегодня"));
    CHECK_EQ(buttons(h.tg.edits.back().keyboard),
             std::string("✓ Записать=30:ok|Категория…=30:ce|Кошелёк…=30:we|✕ Не записывать=30:x"));
    CHECK_EQ(h.tg.sent.size(), 1u); // нового сообщения нет — только «Разбираю…»

    // Запись — тем же путём, что у строгого формата.
    h.wallet.next = push_result(wallet::PushResult::Status::Ok);
    h.bot->handle(press("30:ok"));
    REQUIRE(h.wallet.calls.size() == 1u);
    CHECK_EQ(h.wallet.calls[0].first.category_uuid, std::string("c-1"));
    CHECK_EQ(h.wallet.calls[0].first.wallet_uuid, std::string("w-1"));
    CHECK_EQ(h.wallet.calls[0].first.amount, std::string("200"));
    CHECK(contains(h.tg.edits.back().text, "✓ Записано:"));
}

TEST(ai_not_called_for_strict_ok_no_digit_or_long_text) {
    AiHarness h;
    h.bot->handle(expense_message("350 продукты", 31));
    CHECK(contains(h.last_reply(), "Понял так: 350,00"));
    h.bot->handle(expense_message("привет", 32));
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kUnknown));
    h.bot->handle(expense_message("кофе " + std::string(400, 'x') + " 200", 33));
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kUnknown));
    // Ноль и будущая дата заданы явно и явно неверны — ИИ не поможет.
    h.bot->handle(expense_message("0 кафе", 34));
    h.bot->handle(expense_message("100 кафе 31.12.2099", 35));
    CHECK(h.ai.creates.empty());
}

TEST(ai_disabled_behaves_as_before) {
    Harness h;
    h.link("w-1");
    h.reports.routes = {{"/api/reports/accounts", accounts_json()}};
    h.bot->handle(expense_message("кофе 200", 36));
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kUnknown));
    CHECK(!h.bot->has_pending_ai());
}

TEST(ai_unavailable_falls_back_immediately) {
    AiHarness h;
    h.ai.create_next.status = ai::CreateResult::Status::Unavailable;
    h.bot->handle(expense_message("кофе 200", 37));
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kAiNotUnderstood));
    CHECK(!h.bot->has_pending_ai());

    // Категория не нашлась + ИИ занят — прежние кнопки строгого разбора сразу.
    h.ai.create_next.status = ai::CreateResult::Status::Busy;
    h.bot->handle(expense_message("350 потратил на кофе", 38));
    CHECK(contains(h.last_reply(), "Понял так: 350,00"));
    CHECK(!h.tg.keyboards.back().empty());
}

TEST(ai_category_not_found_falls_back_to_strict_buttons_by_edit) {
    AiHarness h;
    h.bot->handle(expense_message("350 потратил на кофе", 39));
    REQUIRE(h.ai.creates.size() == 1u);
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kAiParsing));

    h.ai.job_next = job(ai::JobResult::Status::Failed, json::object(), "timeout");
    h.bot->ai_tick();
    REQUIRE(!h.tg.edits.empty());
    CHECK_EQ(h.tg.edits.back().message_id, 100);
    CHECK(contains(h.tg.edits.back().text, "Понял так: 350,00")); // строгий разбор, без пометки ИИ
    CHECK(!h.tg.edits.back().keyboard.empty());                  // вопрос о категории кнопками
}

TEST(ai_rejected_not_expense_expired_bad_amount) {
    AiHarness h;
    h.bot->handle(expense_message("200 и 450 такси вчера кофе", 40)); // строгий: категория «и» не найдена
    h.ai.job_next = job(ai::JobResult::Status::Done, {{"outcome", "rejected"}, {"reasons", {"amount_not_in_text"}}});
    h.bot->ai_tick();
    CHECK(contains(h.tg.edits.back().text, "Понял так: 200,00"));

    // not_expense уходит в чат (D3); чат не создан (503) — прежний запасной ответ.
    h.ai.create_next = FakeAi::created("job-2");
    h.ai.chat_create_next.status = ai::CreateResult::Status::Unavailable;
    h.bot->handle(expense_message("кофе 200", 41));
    h.ai.job_next = job(ai::JobResult::Status::Done, {{"outcome", "not_expense"}});
    h.bot->ai_tick();
    CHECK_EQ(h.ai.chat_creates.size(), 1u);
    CHECK_EQ(h.tg.edits.back().text, std::string(bot::texts::kAiNotUnderstood));

    // Сумма не разобралась строгим форматом — ИИ; задание истекло — прежний текст ошибки.
    h.ai.create_next = FakeAi::created("job-3");
    h.bot->handle(expense_message("1,200.50 кафе", 42));
    REQUIRE(h.ai.creates.size() == 3u);
    h.ai.job_next = job(ai::JobResult::Status::NotFound);
    h.bot->ai_tick();
    CHECK(contains(h.tg.edits.back().text, "Не понял сумму"));
    CHECK(!h.bot->has_pending_ai());
}

TEST(ai_gives_up_after_timeout_and_cancels) {
    AiHarness h;
    h.bot->handle(expense_message("кофе 200", 43));
    h.ai.job_next = job(ai::JobResult::Status::Pending);
    h.now += bot::kAiGiveUpSecs - 1;
    h.bot->ai_tick();
    CHECK(h.bot->has_pending_ai());
    h.now += 1;
    h.bot->ai_tick();
    CHECK(!h.bot->has_pending_ai());
    REQUIRE(h.ai.cancels.size() == 1u);
    CHECK_EQ(h.ai.cancels[0], std::string("job-1"));
    CHECK_EQ(h.tg.edits.back().text, std::string(bot::texts::kAiNotUnderstood));
}

TEST(ai_create_retries_once_on_401) {
    AiHarness h;
    h.ai.unauthorized_tokens = {"access-1"};
    h.bot->handle(expense_message("кофе 200", 44));
    REQUIRE(h.ai.creates.size() == 2u);
    CHECK_EQ(h.ai.creates[1].token, std::string("access-2"));
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kAiParsing));
}

TEST(ai_help_line_only_when_enabled) {
    AiHarness h;
    h.bot->handle(private_message("/help"));
    CHECK(contains(h.last_reply(), bot::texts::kHelpAi));
    CHECK(contains(h.last_reply(), "/wallets")); // остальная справка на месте

    h.ai.enabled_value = false;
    h.now += 61; // кеш статуса — минута
    h.bot->handle(private_message("/help"));
    CHECK(!contains(h.last_reply(), bot::texts::kHelpAi));
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kHelp));
}

// ---- Вопросы к ИИ (openspec/changes/add-ai-chat) ----

namespace {

json chat_answer(const std::string& text, const std::string& provider = "lmstudio") {
    return {{"text", text}, {"provider", provider}, {"conversation_id", "tg-x"}, {"steps", 2}};
}

std::string conv_of(const FakeAi& ai, std::size_t i) {
    return ai.chat_creates.at(i).input["conversation_id"].get<std::string>();
}

} // namespace

TEST(chat_routing_questions_vs_expenses) {
    // Без связки — предложение подключиться, wallet-ai не вызывается.
    {
        Harness h;
        FakeAi ai;
        h.bot->enable_ai(&ai);
        h.bot->handle(expense_message("сколько за няню?", 50));
        CHECK_EQ(h.last_reply(), std::string(bot::texts::kNotLinked));
        CHECK(ai.chat_creates.empty());
    }
    // Без WALLET_AI_URL — «Пока не понимаю…», /new и /ai — тоже непонятое.
    {
        Harness h;
        h.link("w-1");
        h.bot->handle(expense_message("сколько за няню?", 51));
        CHECK_EQ(h.last_reply(), std::string(bot::texts::kUnknown));
        h.bot->handle(private_message("/new"));
        CHECK_EQ(h.last_reply(), std::string(bot::texts::kUnknown));
    }

    AiHarness h;
    h.bot->handle(expense_message("сколько за няню?", 52));
    REQUIRE(h.ai.chat_creates.size() == 1u);
    const auto& c = h.ai.chat_creates[0];
    CHECK_EQ(c.input["text"].get<std::string>(), std::string("сколько за няню?"));
    CHECK_EQ(conv_of(h.ai, 0), "tg-" + std::to_string(kUser) + "-" + std::to_string(h.now));
    CHECK_EQ(c.input["now"]["date"].get<std::string>(), std::string("2026-09-21")); // пояс пользователя — Москва
    CHECK_EQ(c.input["now"]["time"].get<std::string>(), std::string("17:13:20"));
    CHECK_EQ(c.key, "tg:" + std::to_string(kUser) + ":52");
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kChatThinking));
    CHECK(h.bot->has_pending_ai());
    CHECK(h.ai.creates.empty()); // не parse_expense

    // Вопрос с цифрами — тоже в чат, а не в разбор траты.
    h.bot->handle(expense_message("Сколько потратил в сентябре 2026", 53));
    CHECK_EQ(h.ai.chat_creates.size(), 2u);
    CHECK(h.ai.creates.empty());

    // Трата своими словами — прежним путём.
    h.bot->handle(expense_message("няня 3000", 54));
    CHECK_EQ(h.ai.creates.size(), 1u);
    CHECK_EQ(h.ai.chat_creates.size(), 2u);
    // Строгая трата и «привет» — как раньше.
    h.bot->handle(expense_message("350 продукты", 55));
    CHECK(contains(h.last_reply(), "Понял так: 350,00"));
    h.bot->handle(expense_message("привет", 56));
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kUnknown));
    CHECK_EQ(h.ai.chat_creates.size(), 2u);
}

TEST(chat_answer_with_provider_signature) {
    AiHarness h;
    h.bot->handle(expense_message("сколько за няню в сентябре?", 60));
    h.ai.job_next = job(ai::JobResult::Status::Pending);
    h.bot->ai_tick();
    CHECK(h.tg.edits.empty());

    h.ai.job_next = job(ai::JobResult::Status::Done, chat_answer("За сентябрь 2026 на Baby Sitter — 2899.00 EUR."));
    h.bot->ai_tick();
    CHECK(!h.bot->has_pending_ai());
    REQUIRE(!h.tg.edits.empty());
    CHECK_EQ(h.tg.edits.back().message_id, 100); // «Думаю…» правится, нового сообщения нет
    CHECK_EQ(h.tg.edits.back().text, std::string("За сентябрь 2026 на Baby Sitter — 2899.00 EUR.\n\n— LM Studio"));
    CHECK_EQ(h.tg.sent.size(), 1u);

    h.bot->handle(expense_message("а за август?", 61));
    h.ai.job_next = job(ai::JobResult::Status::Done, chat_answer("1000.00 EUR.", "claude"));
    h.bot->ai_tick();
    CHECK_EQ(h.tg.edits.back().text, std::string("1000.00 EUR.\n\n— Claude"));

    // Длинный ответ обрезается, подпись остаётся.
    h.bot->handle(expense_message("покажи всё", 62));
    h.ai.job_next = job(ai::JobResult::Status::Done, chat_answer(std::string(5000, 'x')));
    h.bot->ai_tick();
    CHECK(h.tg.edits.back().text.size() <= 4000u);
    CHECK(contains(h.tg.edits.back().text, "\n\n— LM Studio"));
}

TEST(chat_failures_and_timeout) {
    AiHarness h;
    struct Case {
        const char* failure;
        const char* text;
    };
    std::int64_t upd = 70;
    for (const Case& c : {Case{"tools_unavailable", bot::texts::kChatNoData}, Case{"auth_expired", bot::texts::kChatNoData},
                          Case{"provider_refused", bot::texts::kChatRefused}, Case{"timeout", bot::texts::kChatFailed}}) {
        h.bot->handle(expense_message("сколько за такси?", upd++));
        h.ai.job_next = job(ai::JobResult::Status::Failed, json::object(), c.failure);
        h.bot->ai_tick();
        CHECK_EQ(h.tg.edits.back().text, std::string(c.text));
    }
    h.bot->handle(expense_message("сколько за такси?", upd++));
    h.ai.job_next = job(ai::JobResult::Status::NotFound);
    h.bot->ai_tick();
    CHECK_EQ(h.tg.edits.back().text, std::string(bot::texts::kChatFailed));

    // Зависшее задание: до предела ждём, на пределе — отмена и «не успел».
    h.bot->handle(expense_message("сколько за такси?", upd++));
    h.ai.job_next = job(ai::JobResult::Status::Pending);
    h.now += h.config.chat_wait_secs - 1;
    h.bot->ai_tick();
    CHECK(h.bot->has_pending_ai());
    CHECK(h.ai.cancels.empty());
    h.now += 1;
    h.bot->ai_tick();
    CHECK(!h.bot->has_pending_ai());
    CHECK_EQ(h.ai.cancels.size(), 1u);
    CHECK_EQ(h.tg.edits.back().text, std::string(bot::texts::kChatTimeout));

    // Предел chat — свой: parse_expense через 90 с уже сдался бы.
    h.ai.cancels.clear();
    h.bot->handle(expense_message("сколько за такси?", upd++));
    h.now += bot::kAiGiveUpSecs;
    h.bot->ai_tick();
    CHECK(h.bot->has_pending_ai());
}

TEST(chat_not_created_answers_immediately) {
    AiHarness h;
    struct Case {
        ai::CreateResult::Status status;
        const char* text;
    };
    using S = ai::CreateResult::Status;
    std::int64_t upd = 80;
    for (const Case& c : {Case{S::ProviderUnavailable, bot::texts::kChatProviderUnavailable},
                          Case{S::Unavailable, bot::texts::kChatOff}, Case{S::Busy, bot::texts::kChatBusy},
                          Case{S::Error, bot::texts::kChatFailed}}) {
        h.ai.chat_create_next.status = c.status;
        std::size_t sent = h.tg.sent.size();
        h.bot->handle(expense_message("сколько за няню?", upd++));
        CHECK_EQ(h.tg.sent.size(), sent + 1); // одно сообщение — ответ, без «Думаю…»
        CHECK_EQ(h.last_reply(), std::string(c.text));
        CHECK(!h.bot->has_pending_ai());
    }
}

TEST(chat_after_not_expense_in_same_message) {
    AiHarness h;
    h.bot->handle(expense_message("траты на такси за 2 недели", 90)); // нет признаков вопроса, есть цифра
    REQUIRE(h.ai.creates.size() == 1u);
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kAiParsing));

    h.ai.job_next = job(ai::JobResult::Status::Done, {{"outcome", "not_expense"}});
    h.bot->ai_tick();
    REQUIRE(h.ai.chat_creates.size() == 1u);
    CHECK_EQ(h.ai.chat_creates[0].input["text"].get<std::string>(), std::string("траты на такси за 2 недели"));
    CHECK_EQ(h.ai.chat_creates[0].key, "tg:" + std::to_string(kUser) + ":90:chat");
    CHECK_EQ(h.tg.edits.back().message_id, 100);
    CHECK_EQ(h.tg.edits.back().text, std::string(bot::texts::kChatThinking));
    CHECK(h.bot->has_pending_ai()); // задание chat добавлено во время обхода и не потерялось

    h.ai.job_next = job(ai::JobResult::Status::Done, chat_answer("На такси за 2 недели — 120.00 EUR."));
    h.bot->ai_tick();
    CHECK_EQ(h.tg.edits.back().message_id, 100);
    CHECK_EQ(h.tg.edits.back().text, std::string("На такси за 2 недели — 120.00 EUR.\n\n— LM Studio"));
    CHECK_EQ(h.tg.sent.size(), 1u); // всё в одном сообщении
    CHECK(!h.bot->has_pending_ai());

    // Rejected и трата с суммой в начале в чат не уходят.
    h.bot->handle(expense_message("кофе 200", 91));
    h.ai.job_next = job(ai::JobResult::Status::Done, {{"outcome", "rejected"}});
    h.bot->ai_tick();
    CHECK_EQ(h.tg.edits.back().text, std::string(bot::texts::kAiNotUnderstood));
    CHECK_EQ(h.ai.chat_creates.size(), 1u);
}

TEST(chat_dialog_conversation_and_clarification) {
    AiHarness h;
    auto answer = [&](const std::string& text) {
        h.ai.job_next = job(ai::JobResult::Status::Done, chat_answer(text));
        h.bot->ai_tick();
    };
    h.bot->handle(expense_message("сколько за няню", 100));
    answer("За какой месяц?");
    std::string first = conv_of(h.ai, 0);

    // Через минуту «сентябрь» — ответ на уточнение, тот же диалог.
    h.now += 60;
    h.bot->handle(expense_message("сентябрь", 101));
    REQUIRE(h.ai.chat_creates.size() == 2u);
    CHECK_EQ(h.ai.chat_creates[1].input["text"].get<std::string>(), std::string("сентябрь"));
    CHECK_EQ(conv_of(h.ai, 1), first);
    answer("2899.00 EUR.");

    // Окно открывается после любого ответа модели, не только с «?».
    h.bot->handle(expense_message("а без такси", 102));
    REQUIRE(h.ai.chat_creates.size() == 3u);
    CHECK_EQ(conv_of(h.ai, 2), first);
    answer("1500.00 EUR.");

    // Через 11 минут окно закрыто: «сентябрь» — непонятое.
    h.now += 11 * 60;
    h.bot->handle(expense_message("сентябрь", 103));
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kUnknown));
    CHECK_EQ(h.ai.chat_creates.size(), 3u);

    // Вопрос через 12 минут после прошлого — тот же диалог (меньше 30 минут).
    h.bot->handle(expense_message("а за август?", 104));
    REQUIRE(h.ai.chat_creates.size() == 4u);
    CHECK_EQ(conv_of(h.ai, 3), first);
    answer("За какой год?");

    // Строгая трата в окне уточнения идёт прежним путём.
    h.bot->handle(expense_message("200 кафе", 105));
    CHECK(contains(h.last_reply(), "Понял так: 200,00"));
    CHECK_EQ(h.ai.chat_creates.size(), 4u);

    // Уточнение устарело (15 минут) — обычная маршрутизация.
    h.now += 15 * 60;
    h.bot->handle(expense_message("в 2026", 106)); // текст с цифрой — разбор траты, не чат
    CHECK_EQ(h.ai.chat_creates.size(), 4u);
    CHECK_EQ(h.ai.creates.size(), 1u);

    // /new — новый разговор.
    h.bot->handle(private_message("/new"));
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kChatNew));
    h.bot->handle(expense_message("сколько за няню?", 107));
    std::string second = conv_of(h.ai, 4);
    CHECK(second != first);

    // 30 минут без вопросов — тоже новый.
    h.now += bot::kChatIdleSecs;
    h.bot->handle(expense_message("сколько за няню?", 108));
    CHECK(conv_of(h.ai, 5) != second);
    CHECK(conv_of(h.ai, 5) != first);

    // /new без связки — предложение подключиться.
    h.store.delete_link(kUser);
    h.bot->handle(private_message("/new"));
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kNotLinked));
}

TEST(chat_conversation_ids_survive_restart) {
    AiHarness h;
    h.bot->handle(expense_message("сколько за няню?", 110));
    std::string before = conv_of(h.ai, 0);
    // Рестарт через секунду: новый процесс, состояние в памяти потеряно.
    h.now += 1;
    h.rebuild();
    h.bot->enable_ai(&h.ai);
    h.bot->handle(expense_message("сколько за няню?", 111));
    CHECK(conv_of(h.ai, 1) != before);
}

TEST(help_lists_questions_and_ai_commands_when_enabled) {
    AiHarness h;
    h.bot->handle(private_message("/help"));
    std::string help = h.last_reply();
    CHECK(contains(help, bot::texts::kHelpAi));
    CHECK(contains(help, bot::texts::kHelpAsk));
    CHECK(contains(help, "/ai — кто отвечает на вопросы"));
    CHECK(contains(help, "/new — новый разговор"));
    CHECK(help.find("/new — новый разговор") < help.find("/help — эта справка")); // команды — в списке команд

    h.ai.enabled_value = false;
    h.now += 61;
    h.bot->handle(private_message("/help"));
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kHelp));
}

// ---- /ai и согласие (спека ai-provider-choice) ----

namespace {

ai::SettingsResult settings(const std::string& provider, bool claude_available, bool claude_consented) {
    ai::SettingsResult r;
    r.status = ai::SettingsResult::Status::Ok;
    r.settings = {{"provider", provider},
                  {"providers",
                   {{{"id", "lmstudio"}, {"available", true}, {"cloud", false}, {"consented", false},
                     {"requires_consent", false}, {"title", "Локальная модель (LM Studio)"}},
                    {{"id", "claude"}, {"available", claude_available}, {"cloud", true},
                     {"consented", claude_consented}, {"requires_consent", true}, {"title", "Claude (Anthropic)"}}}}};
    return r;
}

ai::SettingsResult settings_status(ai::SettingsResult::Status s) {
    ai::SettingsResult r;
    r.status = s;
    return r;
}

} // namespace

TEST(ai_screen_render) {
    auto s = bot::render_ai_screen(settings("lmstudio", true, false).settings);
    CHECK_EQ(s.text, std::string("Сейчас отвечает: LM Studio"));
    CHECK_EQ(buttons(s.keyboard), std::string("✓ LM Studio=ai:sel:lmstudio|Claude=ai:sel:claude"));

    // Claude с согласием — отдельная кнопка «Отозвать согласие».
    s = bot::render_ai_screen(settings("claude", true, true).settings);
    CHECK_EQ(s.text, std::string("Сейчас отвечает: Claude"));
    CHECK_EQ(buttons(s.keyboard),
             std::string("LM Studio=ai:sel:lmstudio|✓ Claude=ai:sel:claude|Отозвать согласие=ai:revoke:claude"));

    // Недоступный провайдер кнопки не получает.
    s = bot::render_ai_screen(settings("lmstudio", false, false).settings);
    CHECK_EQ(buttons(s.keyboard), std::string("✓ LM Studio=ai:sel:lmstudio"));

    // Мусорный id из ответа не становится кнопкой.
    json odd = settings("lmstudio", true, false).settings;
    odd["providers"].push_back({{"id", "../x"}, {"available", true}});
    CHECK_EQ(buttons(bot::render_ai_screen(odd).keyboard),
             std::string("✓ LM Studio=ai:sel:lmstudio|Claude=ai:sel:claude"));
}

TEST(ai_command_shows_screen_or_unavailable) {
    AiHarness h;
    h.ai.settings_next = settings("lmstudio", true, false);
    h.bot->handle(private_message("/ai"));
    CHECK_EQ(h.last_reply(), std::string("Сейчас отвечает: LM Studio"));
    CHECK_EQ(buttons(h.tg.keyboards.back()), std::string("✓ LM Studio=ai:sel:lmstudio|Claude=ai:sel:claude"));

    h.ai.settings_next = settings_status(ai::SettingsResult::Status::Unavailable);
    h.bot->handle(private_message("/ai"));
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kUnavailable));
    CHECK(h.tg.keyboards.back().empty());

    // Без связки — предложение подключиться, wallet-ai не вызывается.
    int gets = h.ai.settings_gets;
    h.store.delete_link(kUser);
    h.bot->handle(private_message("/ai"));
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kNotLinked));
    CHECK_EQ(h.ai.settings_gets, gets);
}

TEST(ai_choose_claude_with_consent_then_revoke) {
    AiHarness h;
    h.ai.settings_next = settings("lmstudio", true, false);
    h.bot->handle(private_message("/ai")); // message_id 100

    // Первый выбор Claude: 409 — экран согласия, выбор не меняется.
    h.ai.put_results = {settings_status(ai::SettingsResult::Status::ConsentRequired)};
    h.bot->handle(press("ai:sel:claude"));
    REQUIRE(h.ai.settings_puts.size() == 1u);
    CHECK_EQ(h.ai.settings_puts[0], json({{"provider", "claude"}}));
    CHECK_EQ(h.tg.edits.back().message_id, 100);
    CHECK_EQ(h.tg.edits.back().text, std::string(bot::texts::kAiConsent));
    CHECK_EQ(buttons(h.tg.edits.back().keyboard), std::string("Согласен=ai:consent:claude|Отмена=ai:back"));
    CHECK_EQ(h.tg.answers.size(), 1u);

    // «Отмена» — снова экран /ai, PUT не уходил.
    h.bot->handle(press("ai:back"));
    CHECK_EQ(h.ai.settings_puts.size(), 1u);
    CHECK_EQ(h.tg.edits.back().text, std::string("Сейчас отвечает: LM Studio"));

    // «Согласен» — PUT с consent: true, экран под Claude.
    h.ai.put_results = {settings("claude", true, true)};
    h.bot->handle(press("ai:consent:claude"));
    REQUIRE(h.ai.settings_puts.size() == 2u);
    CHECK_EQ(h.ai.settings_puts[1], json({{"provider", "claude"}, {"consent", true}}));
    CHECK_EQ(h.tg.edits.back().text, std::string("Сейчас отвечает: Claude"));
    CHECK_EQ(h.tg.answers.back().text, std::string(bot::texts::kAiDone));

    // Возврат на LM Studio кнопкой.
    h.ai.put_results = {settings("lmstudio", true, true)};
    h.bot->handle(press("ai:sel:lmstudio"));
    CHECK_EQ(h.ai.settings_puts[2], json({{"provider", "lmstudio"}}));
    CHECK_EQ(h.tg.edits.back().text, std::string("Сейчас отвечает: LM Studio"));

    // Отзыв согласия: consent: false, кнопки «Отозвать» больше нет.
    h.ai.put_results = {settings("lmstudio", true, false)};
    h.bot->handle(press("ai:revoke:claude"));
    CHECK_EQ(h.ai.settings_puts[3], json({{"provider", "claude"}, {"consent", false}}));
    CHECK_EQ(h.tg.edits.back().text, std::string("Сейчас отвечает: LM Studio"));
    CHECK(buttons(h.tg.edits.back().keyboard).find("Отозвать") == std::string::npos);

    // 400 provider_unavailable — ответ на нажатие «Сейчас недоступен».
    h.ai.put_results = {settings_status(ai::SettingsResult::Status::ProviderUnavailable)};
    std::size_t edits = h.tg.edits.size();
    h.bot->handle(press("ai:sel:claude"));
    CHECK_EQ(h.tg.answers.back().text, std::string(bot::texts::kAiProviderNotAvailable));
    CHECK_EQ(h.tg.edits.size(), edits);
    // На каждое нажатие — ровно один ответ.
    CHECK_EQ(h.tg.answers.size(), 6u);
}

TEST(ai_callback_untrusted_and_link_checked) {
    AiHarness h;
    h.ai.settings_next = settings("lmstudio", true, false);
    h.bot->handle(press("ai:sel:../../admin"));
    REQUIRE(h.tg.answers.size() == 1u);
    CHECK_EQ(h.tg.answers[0].text, std::string(""));
    h.bot->handle(press("ai:sel:claude:x"));
    h.bot->handle(press("ai:"));
    CHECK_EQ(h.tg.answers.size(), 3u);
    CHECK(h.ai.settings_puts.empty());
    CHECK_EQ(h.ai.settings_gets, 0);

    // Связка проверяется на каждом нажатии.
    h.store.delete_link(kUser);
    h.bot->handle(press("ai:sel:lmstudio"));
    CHECK_EQ(h.tg.answers.back().text, std::string(bot::texts::kNotLinked));
    CHECK(h.tg.answers.back().alert);
    CHECK(h.ai.settings_puts.empty());

    // Без WALLET_AI_URL кнопки ai: тоже ничего не делают.
    Harness plain;
    plain.link("w-1");
    plain.bot->handle(press("ai:sel:lmstudio"));
    REQUIRE(plain.tg.answers.size() == 1u);
    CHECK_EQ(plain.tg.answers[0].text, std::string(""));
}

TEST(menu_commands_match_help_and_api_limits) {
    auto names = [](const std::vector<telegram::BotCommand>& cmds) {
        std::string out;
        for (const auto& c : cmds) out += (out.empty() ? "" : ",") + c.command;
        return out;
    };
    CHECK_EQ(names(bot::menu_commands(false)), std::string("wallets,last,categories,debts,lend,borrow,repay,default,tz,help,unlink"));
    CHECK_EQ(names(bot::menu_commands(true)), std::string("wallets,last,categories,debts,lend,borrow,repay,ai,new,default,tz,help,unlink"));

    // Каждая команда меню есть в /help (с ИИ — в строках команд ИИ) и
    // проходит лимиты Bot API: [a-z0-9_]{1,32}, описание 1..256.
    std::string help = std::string(bot::texts::kHelp) + bot::texts::kHelpAiCommands;
    for (const auto& c : bot::menu_commands(true)) {
        CHECK(contains(help, "/" + c.command + " "));
        CHECK(!c.command.empty() && c.command.size() <= 32);
        for (char ch : c.command) CHECK((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_');
        CHECK(!c.description.empty() && c.description.size() <= 256);
    }
}

// Переписка с test 2026-11-04: модель переспрашивает без «?», ответ — то
// словами, то датами.
TEST(chat_reply_window_after_imperative_answer) {
    AiHarness h;
    auto answer = [&](const std::string& text) {
        h.ai.job_next = job(ai::JobResult::Status::Done, chat_answer(text));
        h.bot->ai_tick();
    };
    h.bot->handle(expense_message("сколько за няню?", 120));
    answer("Я могу посчитать расход за категорию \"Baby Sitter\" только если вы укажете период. Укажите, "
           "пожалуйста, даты.");
    std::string conv = conv_of(h.ai, 0);

    // «сентябрь. да» — без цифр: в тот же диалог, а не «Пока не понимаю».
    h.now += 30;
    h.bot->handle(expense_message("сентябрь. да", 121));
    REQUIRE(h.ai.chat_creates.size() == 2u);
    CHECK_EQ(conv_of(h.ai, 1), conv);
    answer("Укажите конечную дату, например с 2026-10-01 по 2026-10-31.");

    // Даты начинаются с цифры: строгий разбор падает на сумме, parse_expense
    // говорит not_expense — текст уходит в тот же диалог, «Разбираю…» → «Думаю…».
    h.now += 30;
    h.bot->handle(expense_message("2026-10-01 по 2026-10-31", 122));
    REQUIRE(h.ai.creates.size() == 1u);
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kAiParsing));
    std::int64_t parsing_id = h.tg.next_message_id - 1;
    h.ai.job_next = job(ai::JobResult::Status::Done, {{"outcome", "not_expense"}});
    h.bot->ai_tick();
    REQUIRE(h.ai.chat_creates.size() == 3u);
    CHECK_EQ(h.ai.chat_creates[2].input["text"].get<std::string>(), std::string("2026-10-01 по 2026-10-31"));
    CHECK_EQ(conv_of(h.ai, 2), conv);
    CHECK_EQ(h.ai.chat_creates[2].key, "tg:" + std::to_string(kUser) + ":122:chat");
    CHECK_EQ(h.tg.edits.back().message_id, parsing_id);
    CHECK_EQ(h.tg.edits.back().text, std::string(bot::texts::kChatThinking));
    answer("За октябрь 2026 на Baby Sitter — 2899.00 EUR.");
    CHECK_EQ(h.tg.edits.back().text, std::string("За октябрь 2026 на Baby Sitter — 2899.00 EUR.\n\n— LM Studio"));

    // В окне трата своими словами — всё ещё трата (через parse_expense).
    h.bot->handle(expense_message("кофе 200", 123));
    CHECK_EQ(h.ai.creates.size(), 2u);
    CHECK_EQ(h.ai.chat_creates.size(), 3u);
    h.ai.job_next = job(ai::JobResult::Status::Done, draft_result("200", "Кафе"));
    h.bot->ai_tick();
    CHECK(contains(h.tg.edits.back().text, "Понял из текста"));

    // Сумма не разобралась, not_expense, чат не создан — прежний текст ошибки суммы.
    h.ai.chat_create_next.status = ai::CreateResult::Status::Unavailable;
    h.bot->handle(expense_message("1,200.50 кафе", 124));
    h.ai.job_next = job(ai::JobResult::Status::Done, {{"outcome", "not_expense"}});
    h.bot->ai_tick();
    CHECK(contains(h.tg.edits.back().text, "Не понял сумму"));
}

// ---- Ответ по мере генерации (change chat-live-reply) ----

TEST(chat_live_reply_draft_grows_then_final_answer) {
    AiHarness h;
    h.bot->handle(expense_message("сколько за няню в сентябре?", 80));
    h.ai.job_next = job(ai::JobResult::Status::Pending);
    h.ai.events_script = {FakeAi::window({FakeAi::ev(1, "delta", {{"text", "За сентябрь"}})}),
                          FakeAi::window({}),
                          FakeAi::window({FakeAi::ev(2, "delta", {{"text", " — 2899.00 EUR."}})})};
    h.bot->ai_tick(); // первое окно: черновик
    REQUIRE(!h.tg.edits.empty());
    CHECK_EQ(h.tg.edits.back().text, std::string("За сентябрь"));
    CHECK(h.ai.gets.empty()); // пока поток идёт, статус не опрашивается
    size_t edits_after_first = h.tg.edits.size();
    h.bot->ai_tick(); // пустое окно, то же время — правок нет
    CHECK_EQ(h.tg.edits.size(), edits_after_first);
    h.now += 2;
    h.bot->ai_tick(); // прошло 2 с — черновик растёт
    CHECK_EQ(h.tg.edits.back().text, std::string("За сентябрь — 2899.00 EUR."));
    // Окна продолжают с последнего принятого id.
    CHECK_EQ(h.ai.events_after.size(), 3u);
    CHECK_EQ(h.ai.events_after[0], 0);
    CHECK_EQ(h.ai.events_after[1], 1);
    CHECK_EQ(h.ai.events_after[2], 1);

    // done в потоке — идём за итогом в get_job: подпись провайдера.
    h.ai.events_script = {FakeAi::window({FakeAi::ev(3, "done", json::object())})};
    h.ai.job_next = job(ai::JobResult::Status::Done, chat_answer("За сентябрь — 2899.00 EUR."));
    h.bot->ai_tick();
    CHECK(!h.bot->has_pending_ai());
    CHECK_EQ(h.tg.edits.back().text, std::string("За сентябрь — 2899.00 EUR.\n\n— LM Studio"));
    CHECK_EQ(h.tg.sent.size(), 1u); // сообщение одно, правится
}

TEST(chat_live_reply_tool_resets_draft) {
    AiHarness h;
    h.bot->handle(expense_message("сколько за няню?", 81));
    h.ai.job_next = job(ai::JobResult::Status::Pending);
    h.ai.events_script = {FakeAi::window({FakeAi::ev(1, "delta", {{"text", "Сейчас посмотрю"}})}),
                          FakeAi::window({FakeAi::ev(2, "tool", {{"name", "balance"}, {"outcome", "ok"}})})};
    h.bot->ai_tick();
    CHECK_EQ(h.tg.edits.back().text, std::string("Сейчас посмотрю"));
    h.now += 2;
    h.bot->ai_tick();
    CHECK_EQ(h.tg.edits.back().text, std::string("Смотрю данные..")); // черновик не ответ; точки бегут
    // Ответ после инструмента заменяет статус.
    h.ai.events_script = {FakeAi::window({FakeAi::ev(3, "delta", {{"text", "Готово"}})})};
    h.now += 2;
    h.bot->ai_tick();
    CHECK_EQ(h.tg.edits.back().text, std::string("Готово"));
}

TEST(chat_live_reply_no_stream_falls_back_to_polling) {
    AiHarness h; // events_script пуст: /events отвечает 404
    h.bot->handle(expense_message("сколько за няню в сентябре?", 82));
    h.ai.job_next = job(ai::JobResult::Status::Pending);
    h.bot->ai_tick();
    h.bot->ai_tick();
    CHECK_EQ(h.ai.events_after.size(), 1u); // 404 запомнен на задание: больше не спрашиваем
    CHECK_EQ(h.ai.gets.size(), 2u);         // статус опрашивается как раньше
    CHECK(h.tg.edits.empty());
    h.ai.job_next = job(ai::JobResult::Status::Done, chat_answer("1000.00 EUR."));
    h.bot->ai_tick();
    CHECK_EQ(h.tg.edits.back().text, std::string("1000.00 EUR.\n\n— LM Studio"));
}

TEST(chat_live_reply_busy_or_error_polls_status_and_window_zero_disables) {
    AiHarness h;
    h.bot->handle(expense_message("сколько за няню в сентябре?", 83));
    ai::EventsResult busy;
    busy.status = ai::EventsResult::Status::Busy;
    h.ai.events_script = {busy};
    h.ai.job_next = job(ai::JobResult::Status::Pending);
    h.bot->ai_tick();
    CHECK_EQ(h.ai.gets.size(), 1u); // 429: этот тик — опрос статуса

    // Окно 0 — поток выключен: событий не запрашиваем, статус опрашиваем.
    AiHarness off;
    off.config.chat_stream_window_ms = 0;
    off.rebuild();
    off.bot->enable_ai(&off.ai);
    off.bot->handle(expense_message("сколько за няню в сентябре?", 84));
    off.ai.job_next = job(ai::JobResult::Status::Pending);
    off.ai.events_script = {FakeAi::window({FakeAi::ev(1, "delta", {{"text", "x"}})})};
    off.bot->ai_tick();
    CHECK(off.ai.events_after.empty());
    CHECK_EQ(off.ai.gets.size(), 1u);
    CHECK(off.tg.edits.empty());
}

TEST(chat_thinking_dots_run_while_waiting) {
    AiHarness h; // потока нет: опрос статуса, точки всё равно бегут
    h.bot->handle(expense_message("сколько за няню в сентябре?", 90));
    h.ai.job_next = job(ai::JobResult::Status::Pending);
    h.bot->ai_tick();
    CHECK(h.tg.edits.empty()); // «Думаю…» только что показано
    h.now += 1;
    h.bot->ai_tick();
    CHECK(h.tg.edits.empty()); // чаще раза в 2 с не правим (лимит Telegram)
    h.now += 1; // 2 с
    h.bot->ai_tick();
    REQUIRE(h.tg.edits.size() == 1u);
    CHECK_EQ(h.tg.edits.back().text, std::string("Думаю.."));
    h.now += 2;
    h.bot->ai_tick();
    CHECK_EQ(h.tg.edits.back().text, std::string("Думаю..."));
    h.now += 2;
    h.bot->ai_tick();
    CHECK_EQ(h.tg.edits.back().text, std::string("Думаю.")); // по кругу
    // Ответ заменяет точки итогом с подписью.
    h.ai.job_next = job(ai::JobResult::Status::Done, chat_answer("1000.00 EUR."));
    h.bot->ai_tick();
    CHECK_EQ(h.tg.edits.back().text, std::string("1000.00 EUR.\n\n— LM Studio"));
}

// ---- Долги (change telegram-debts): /debts, /lend, /borrow, /repay ----

namespace {

json debt_wallet(const std::string& uuid, const std::string& name, const std::string& iso, const std::string& symbol,
                 const std::string& counterparty) {
    return {{"uuid", uuid},       {"name", name},      {"kind", "wallet"},      {"system_kind", 0},
            {"is_archived", false}, {"icon_sha256", ""}, {"currency_uuid", "c-" + iso}, {"iso_code", iso},
            {"symbol", symbol},   {"precision", "2"},  {"counterparty_uuid", counterparty}};
}

// Кошельки и категории + долговые кошельки пяти контрагентов.
json accounts_with_debts() {
    json a = accounts_json();
    for (const auto& w : {debt_wallet("d-1", "Вася · USD", "USD", "$", "cp-1"),
                          debt_wallet("d-2", "Вася · RUB", "RUB", "₽", "cp-1"),
                          debt_wallet("d-3", "Пётр · RUB", "RUB", "₽", "cp-2"),
                          debt_wallet("d-4", "Пётр · RUB · 2", "RUB", "₽", "cp-2"),
                          debt_wallet("d-5", "Анна · USD", "USD", "$", "cp-3"),
                          debt_wallet("d-6", "Зоя · USD", "USD", "$", "cp-4")}) {
        a["accounts"].push_back(w);
    }
    return a;
}

json debt_row(const std::string& uuid, const std::string& name, const std::string& symbol, const std::string& balance,
              const std::string& due = "") {
    return {{"account_uuid", uuid},    {"account_name", name},   {"is_archived", false},
            {"currency_uuid", "c-x"},  {"symbol", symbol},       {"precision", "2"},
            {"due_date", due.empty() ? json(nullptr) : json(due)}, {"comment", ""},
            {"balance_from", "0"},     {"inflow", "0"},          {"outflow", "0"},
            {"balance_to", balance},   {"balance_to_eq", nullptr}, {"inflow_eq", nullptr},
            {"outflow_eq", nullptr}};
}

json debt_cp(const std::string& uuid, const std::string& name, std::vector<json> rows) {
    return {{"counterparty_uuid", uuid}, {"name", name}, {"is_archived", false},
            {"balance_eq", nullptr},     {"incomplete", false}, {"accounts", rows}};
}

json debts_report(std::vector<json> cps, bool incomplete = false) {
    return {{"counterparties", cps}, {"receivable_eq", "1000"}, {"payable_eq", "200"},
            {"balance_eq", "800"},   {"incomplete", incomplete}, {"eq_currency_uuid", "c-rub"}};
}

// Вася: «USD» +100 до 31.12.2026 и «RUB» −200; Пётр: два займа в рублях;
// Анна: заём только в долларах; Зоя: закрытый заём.
json sample_debts_report() {
    return debts_report({
        debt_cp("cp-1", "Вася", {debt_row("d-1", "Вася · USD", "$", "100.00", "2026-12-31"),
                                 debt_row("d-2", "Вася · RUB", "₽", "-200.00")}),
        debt_cp("cp-2", "Пётр", {debt_row("d-3", "Пётр · RUB", "₽", "10.00", "2027-01-15"),
                                 debt_row("d-4", "Пётр · RUB · 2", "₽", "20.00")}),
        debt_cp("cp-3", "Анна", {debt_row("d-5", "Анна · USD", "$", "50.00")}),
        debt_cp("cp-4", "Зоя", {debt_row("d-6", "Зоя · USD", "$", "0.00")}),
    });
}

std::string rub(const std::string& amount) { return text::format_amount(amount, "2", "₽"); }
std::string usd(const std::string& amount) { return text::format_amount(amount, "2", "$"); }

// Связанный чат, кошелёк по умолчанию «Тинькофф» (RUB), отчёты в маршрутах.
struct DebtHarness : Harness {
    DebtHarness() {
        link("w-1");
        reports.routes = {{"/api/reports/accounts", accounts_with_debts()},
                          {"/api/reports/debts", sample_debts_report()}};
        wallet.next = push_result(wallet::PushResult::Status::Ok);
    }
    void set_debts(const json& report) {
        for (auto& r : reports.routes) {
            if (r.first == "/api/reports/debts") r.second = report;
        }
    }
};

} // namespace

TEST(debts_command_lists_blocks_and_totals) {
    DebtHarness h;
    h.bot->handle(private_message("/debts"));
    const std::string out = h.last_reply();
    CHECK(out.find("Долги:") == 0u);
    CHECK(contains(out, "Вася\n• Вася · USD: " + usd("100") + " — мне должны, до 31.12.2026"));
    CHECK(contains(out, "• Вася · RUB: " + rub("200") + " — я должен"));
    CHECK(contains(out, "Пётр\n• Пётр · RUB: " + rub("10") + " — мне должны, до 15.01.2027"));
    CHECK(contains(out, "• Пётр · RUB · 2: " + rub("20") + " — мне должны")); // два займа — отдельными строками
    CHECK(out.find("Зоя") == std::string::npos);                             // закрытый заём не показывается
    CHECK(contains(out, "Мне должны: " + rub("1000") + " · Я должен: " + rub("200")));
    // Сегодня в поясе пользователя, конец дня включительно, эквивалент — рубли (кошелёк по умолчанию).
    CHECK_EQ(count_calls(h.reports,
                         "/api/reports/debts?from=2026-09-21T00:00:00&to=2026-09-21T23:59:59&eq_currency=RUB"),
             1u);
    CHECK(h.wallet.calls.empty());
}

TEST(debts_command_empty_and_incomplete) {
    DebtHarness h;
    h.set_debts(debts_report({debt_cp("cp-4", "Зоя", {debt_row("d-6", "Зоя · USD", "$", "0.00")})}));
    h.bot->handle(private_message("/debts"));
    CHECK_EQ(h.last_reply(), std::string("Долгов нет."));

    h.set_debts(debts_report({debt_cp("cp-3", "Анна", {debt_row("d-5", "Анна · USD", "$", "50.00")})}, true));
    h.bot->handle(private_message("/debts"));
    CHECK(contains(h.last_reply(), "(без учёта кошельков без курса)"));
}

TEST(debts_command_filters_by_counterparty_name) {
    DebtHarness h;
    h.bot->handle(private_message("/debts ПЁТ"));
    CHECK(contains(h.last_reply(), "Пётр\n• Пётр · RUB"));
    CHECK(h.last_reply().find("Вася") == std::string::npos);
    CHECK(h.last_reply().find("Мне должны:") == std::string::npos); // итоги — только у общего списка

    h.bot->handle(private_message("/debts зоя"));
    CHECK_EQ(h.last_reply(), std::string("У «Зоя» долгов нет."));

    h.bot->handle(private_message("/debts коля"));
    CHECK(contains(h.last_reply(), "Не знаю контрагента «коля»."));
    CHECK(contains(h.last_reply(), "Вася, Пётр, Анна")); // у кого есть долги

    // Неоднозначный префикс: два контрагента на «а»/«п» — берём «А» с Анной и Агатой.
    json r = sample_debts_report();
    r["counterparties"].push_back(debt_cp("cp-9", "Агата", {debt_row("d-9", "Агата · USD", "$", "5.00")}));
    h.set_debts(r);
    h.bot->handle(private_message("/debts а"));
    CHECK(contains(h.last_reply(), "Подходит несколько контрагентов, уточните:"));
    CHECK(contains(h.last_reply(), "• Анна"));
    CHECK(contains(h.last_reply(), "• Агата"));
}

TEST(debts_command_service_failures_and_not_linked) {
    Harness unlinked;
    unlinked.bot->handle(private_message("/debts"));
    CHECK_EQ(unlinked.last_reply(), std::string(bot::texts::kNotLinked));
    CHECK(unlinked.reports.calls.empty());

    DebtHarness h;
    h.reports.routes = {{"/api/reports/accounts", accounts_with_debts()}}; // /debts — 500 «нет маршрута»
    h.bot->handle(private_message("/debts"));
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kUnavailable));

    // 401 на токен из кеша — один повтор с новым (общий путь report_get).
    DebtHarness retry;
    retry.reports.unauthorized_tokens = {"access-1"};
    retry.bot->handle(private_message("/debts"));
    CHECK(contains(retry.last_reply(), "Долги:"));
    CHECK_EQ(retry.auth.token_calls.size(), 2u);
}

TEST(wallets_shows_debts_line_and_hides_debt_wallets) {
    DebtHarness h;
    h.reports.routes.insert(h.reports.routes.begin(),
                            {"/api/reports/balance", json::parse(R"({"accounts": [], "total_eq": "0"})")});
    h.bot->handle(private_message("/wallets"));
    const std::string out = h.last_reply();
    CHECK(contains(out, "Долги: мне должны " + rub("1000") + " · я должен " + rub("200") + " — /debts"));
    CHECK(out.find("Вася") == std::string::npos); // долговые кошельки не перечисляются
    CHECK(out.find("Пётр") == std::string::npos);

    h.set_debts(debts_report({}));
    h.bot->handle(private_message("/wallets"));
    CHECK(h.last_reply().find("Долги:") == std::string::npos);
}

TEST(debt_wallets_are_not_expense_wallets) {
    DebtHarness h;
    h.bot->handle(expense_message("100 кафе @вася", 60));
    // «@вася» — неизвестный кошелёк: кнопки только с обычными кошельками.
    REQUIRE(!h.tg.keyboards.empty());
    const std::string b = buttons(h.tg.keyboards.back());
    CHECK(contains(b, "Тинькофф"));
    CHECK(b.find("Вася") == std::string::npos);
}

TEST(debt_help_and_usage_without_services) {
    DebtHarness h;
    h.bot->handle(private_message("/help"));
    CHECK(contains(h.last_reply(), "/debts [имя]"));
    CHECK(contains(h.last_reply(), "/lend <кому> <сумма>"));
    CHECK(contains(h.last_reply(), "/borrow <у кого> <сумма>"));
    CHECK(contains(h.last_reply(), "/repay <кто> <сумма>"));

    h.bot->handle(private_message("/lend Вася"));
    CHECK_EQ(h.last_reply(), std::string("Использование: /lend <кому> <сумма> [валюта] [@кошелёк] [дата] [// комментарий]"));
    h.bot->handle(private_message("/borrow"));
    CHECK(contains(h.last_reply(), "Использование: /borrow <у кого> <сумма>"));
    h.bot->handle(private_message("/repay 500"));
    CHECK(contains(h.last_reply(), "Использование: /repay <кто> <сумма>"));
    CHECK(h.reports.calls.empty()); // без обращений к сервисам
    CHECK(h.auth.token_calls.empty());
    CHECK(h.wallet.calls.empty());
}

TEST(debt_commands_need_a_linked_chat) {
    Harness h;
    h.bot->handle(private_message("/lend Вася 100"));
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kNotLinked));
    h.bot->handle(private_message("/repay Вася 100"));
    CHECK_EQ(h.last_reply(), std::string(bot::texts::kNotLinked));
    CHECK(h.reports.calls.empty());
    CHECK(h.wallet.calls.empty());
}

TEST(lend_card_save_writes_transfer_into_debt_wallet) {
    DebtHarness h;
    h.bot->handle(expense_message("/lend Вася 5000 usd @revolut вчера // на такси", 70));
    // Карточка сразу: заём один в долларах, кошелёк назван.
    CHECK(contains(h.last_reply(), "Понял так: Дал: Вася · USD, " + usd("5000") + ", из «Revolut», вчера — на такси"));
    REQUIRE(!h.tg.keyboards.empty());
    CHECK(contains(buttons(h.tg.keyboards.back()), "✓ Записать=dt:70:ok"));
    CHECK(h.wallet.calls.empty()); // записывается только после «✓ Записать»

    h.bot->handle(press("dt:70:ok"));
    REQUIRE(h.wallet.calls.size() == 1u);
    const wallet::Expense& e = h.wallet.calls[0].first;
    CHECK_EQ(e.wallet_uuid, std::string("w-2"));   // acc_fr: кошелёк пользователя
    CHECK_EQ(e.category_uuid, std::string("d-1")); // acc_to: долговой кошелёк
    CHECK_EQ(e.amount, std::string("5000"));
    CHECK_EQ(e.comment, std::string("на такси"));
    CHECK(contains(e.date, "2026-09-20 12:00:00"));
    CHECK(uuidgen::looks_valid(e.batch_id));
    CHECK(uuidgen::looks_valid(e.op_uuid));

    const std::string done = h.tg.edits.back().text;
    CHECK(contains(done, "✓ Записано: дал Вася · USD " + usd("5000") + "."));
    CHECK(contains(done, "Остаток: "));
    CHECK(contains(done, "— мне должны"));
    CHECK(h.tg.edits.back().keyboard.empty());
    CHECK_EQ(h.tg.answers.back().text, std::string("Записано."));

    // Повторный клик — «уже записано», без второго push.
    h.bot->handle(press("dt:70:ok"));
    CHECK_EQ(h.wallet.calls.size(), 1u);
    CHECK_EQ(h.tg.answers.back().text, std::string("Уже записано."));
    CHECK(contains(metrics::render(), "tg_debt_push_total{result=\"saved\"}"));
}

TEST(borrow_goes_from_debt_wallet_to_user_wallet) {
    DebtHarness h;
    h.bot->handle(expense_message("/borrow Анна 300 @revolut", 71));
    CHECK(contains(h.last_reply(), "Понял так: Взял: Анна · USD, " + usd("300") + ", на «Revolut», сегодня"));
    h.bot->handle(press("dt:71:ok"));
    REQUIRE(h.wallet.calls.size() == 1u);
    CHECK_EQ(h.wallet.calls[0].first.wallet_uuid, std::string("d-5")); // из долгового кошелька
    CHECK_EQ(h.wallet.calls[0].first.category_uuid, std::string("w-2"));
    CHECK(contains(h.tg.edits.back().text, "✓ Записано: взял Анна · USD " + usd("300") + "."));
}

TEST(repay_direction_follows_balance_sign) {
    DebtHarness h;
    // Анна должна мне (+50): вернули — из долгового кошелька в мой.
    h.bot->handle(expense_message("/repay Анна 20 @revolut", 72));
    CHECK(contains(h.last_reply(), "Вернули: Анна · USD, " + usd("20") + ", на «Revolut»"));
    h.bot->handle(press("dt:72:ok"));
    REQUIRE(h.wallet.calls.size() == 1u);
    CHECK_EQ(h.wallet.calls[0].first.wallet_uuid, std::string("d-5"));
    CHECK_EQ(h.wallet.calls[0].first.category_uuid, std::string("w-2"));

    // Я должен Васе (−200 в рублях): возвращаю — из моего кошелька в долговой.
    h.bot->handle(expense_message("/repay Вася 40 руб", 73));
    CHECK(contains(h.last_reply(), "Вернул: Вася · RUB, " + rub("40") + ", из «Тинькофф»"));
    h.bot->handle(press("dt:73:ok", 101));
    REQUIRE(h.wallet.calls.size() == 2u);
    CHECK_EQ(h.wallet.calls[1].first.wallet_uuid, std::string("w-1"));
    CHECK_EQ(h.wallet.calls[1].first.category_uuid, std::string("d-2"));
}

TEST(repay_zero_balance_refuses) {
    DebtHarness h;
    h.bot->handle(expense_message("/repay Зоя 10 @revolut", 74));
    CHECK_EQ(h.last_reply(),
             std::string("Долга перед «Зоя» нет — вернуть нечего. Для нового займа используйте /lend или /borrow."));
    CHECK(h.wallet.calls.empty());
    // Ни карточки, ни черновика: кнопки отвечают «устарело».
    h.bot->handle(press("dt:74:ok"));
    CHECK(h.wallet.calls.empty());
}

TEST(lend_without_loan_or_counterparty_tells_where_to_create) {
    DebtHarness h;
    h.bot->handle(private_message("/lend Вася 10 евро"));
    CHECK_EQ(h.last_reply(), std::string("У «Вася» нет займа в EUR. Заведите его в приложении: Кошельки → Новый заём — и повторите команду."));

    h.bot->handle(private_message("/lend Коля 100"));
    CHECK(contains(h.last_reply(), "Не знаю контрагента «Коля»."));
    CHECK(contains(h.last_reply(), "Вася, Пётр, Анна"));
    CHECK(h.wallet.calls.empty());
}

TEST(lend_two_loans_in_one_currency_asks_which) {
    DebtHarness h;
    h.bot->handle(expense_message("/lend Пётр 500", 75));
    CHECK(contains(h.last_reply(), "Какой заём у «Пётр»?"));
    const std::string b = buttons(h.tg.keyboards.back());
    CHECK(contains(b, "Пётр · RUB (" + rub("10") + ", до 15.01.2027)=dt:75:l:0"));
    CHECK(contains(b, "Пётр · RUB · 2 (" + rub("20") + ")=dt:75:l:1"));
    CHECK(h.wallet.calls.empty());

    // Выбор второго займа — карточка с ним, потом запись в него.
    h.bot->handle(press("dt:75:l:1"));
    CHECK(contains(h.tg.edits.back().text, "Понял так: Дал: Пётр · RUB · 2, " + rub("500") + ", из «Тинькофф»"));
    h.bot->handle(press("dt:75:ok"));
    REQUIRE(h.wallet.calls.size() == 1u);
    CHECK_EQ(h.wallet.calls[0].first.category_uuid, std::string("d-4"));

    // Индекс, которого не предлагали (чужой заём), не принимается.
    DebtHarness h2;
    h2.bot->handle(expense_message("/lend Пётр 500", 76));
    h2.bot->handle(press("dt:76:l:2")); // индекса 2 у Петра нет (два займа)
    CHECK(h2.tg.edits.empty());
    h2.bot->handle(press("dt:76:l:99"));
    CHECK(h2.tg.edits.empty());
    CHECK(h2.wallet.calls.empty());
}

TEST(lend_other_currency_loan_asks_for_wallet_in_loan_currency) {
    DebtHarness h;
    // Кошелёк по умолчанию — рубли, заём Анны — доллары: «Revolut» — только по выбору.
    h.bot->handle(expense_message("/lend Анна 100", 77));
    CHECK(contains(h.last_reply(), "Заём «Анна · USD» — в USD"));
    CHECK(contains(h.last_reply(), "Конвертации нет"));
    const std::string b = buttons(h.tg.keyboards.back());
    CHECK(contains(b, "Revolut · $=dt:77:w:1"));
    CHECK(b.find("Тинькофф") == std::string::npos);
    CHECK(h.wallet.calls.empty());

    h.bot->handle(press("dt:77:w:1"));
    CHECK(contains(h.tg.edits.back().text, "Дал: Анна · USD, " + usd("100") + ", из «Revolut»"));
    h.bot->handle(press("dt:77:ok"));
    REQUIRE(h.wallet.calls.size() == 1u);
    CHECK_EQ(h.wallet.calls[0].first.wallet_uuid, std::string("w-2"));
    CHECK_EQ(h.wallet.calls[0].first.category_uuid, std::string("d-5"));

    // Рублёвый кошелёк не предлагался — нажать его нельзя.
    DebtHarness h2;
    h2.bot->handle(expense_message("/lend Анна 100", 78));
    h2.bot->handle(press("dt:78:w:0"));
    CHECK(h2.tg.edits.empty());
    CHECK(h2.wallet.calls.empty());
}

TEST(debt_card_can_change_wallet_within_loan_currency) {
    DebtHarness h;
    h.bot->handle(expense_message("/lend Вася 10 usd @revolut", 79));
    h.bot->handle(press("dt:79:we"));
    CHECK(contains(h.tg.edits.back().text, "Какой кошелёк?"));
    CHECK(contains(buttons(h.tg.edits.back().keyboard), "Revolut · $=dt:79:w:1"));
    CHECK(buttons(h.tg.edits.back().keyboard).find("Тинькофф") == std::string::npos);
}

TEST(debt_cancel_drops_draft) {
    DebtHarness h;
    h.bot->handle(expense_message("/lend Вася 10 usd @revolut", 80));
    h.bot->handle(press("dt:80:x"));
    CHECK(contains(h.tg.edits.back().text, "✕ Не записано: Дал: Вася · USD"));
    CHECK(h.tg.edits.back().keyboard.empty());
    h.bot->handle(press("dt:80:ok"));
    CHECK(h.wallet.calls.empty());
    CHECK_EQ(h.tg.answers.back().text, std::string(bot::texts::kDraftStale));
}

TEST(debt_buttons_are_separate_from_expense_buttons_and_owner_bound) {
    DebtHarness h;
    h.bot->handle(expense_message("/lend Вася 10 usd @revolut", 81));
    const std::size_t edits = h.tg.edits.size();
    // Кнопка траты на долговом черновике — молча мимо.
    h.bot->handle(press("81:ok"));
    CHECK(h.wallet.calls.empty());
    CHECK_EQ(h.tg.edits.size(), edits);
    // Чужой пользователь с чужим черновиком.
    h.bot->handle(press("dt:81:ok", 100, 777));
    CHECK(h.wallet.calls.empty());
    // Кнопка долга на черновике траты — тоже мимо.
    h.bot->handle(expense_message("350 продукты", 82));
    h.bot->handle(press("dt:82:ok", 101));
    CHECK(h.wallet.calls.empty());
    // Мусор.
    h.bot->handle(press("dt:81:zz"));
    h.bot->handle(press("dt:ab:ok"));
    CHECK(h.wallet.calls.empty());
}

TEST(debt_save_rechecks_loan_before_writing) {
    DebtHarness h;
    h.bot->handle(expense_message("/lend Анна 100 usd @revolut", 83));
    // Между черновиком и «✓» заём Анны архивировали: из отчёта и справочника он пропал.
    json acc = accounts_with_debts();
    json filtered = json::object();
    filtered["accounts"] = json::array();
    for (const auto& a : acc["accounts"]) {
        if (a["uuid"] != "d-5") filtered["accounts"].push_back(a);
    }
    h.reports.routes = {{"/api/reports/accounts", filtered},
                        {"/api/reports/debts", debts_report({debt_cp("cp-3", "Анна", {})})}};
    h.bot->handle(press("dt:83:ok"));
    CHECK(h.wallet.calls.empty());
    CHECK(contains(h.tg.edits.back().text, "✕ Не записано"));
    CHECK(contains(h.tg.edits.back().text, "заём архивировали или удалили"));
}

TEST(debt_save_offers_other_loan_when_chosen_one_is_gone) {
    DebtHarness h;
    h.bot->handle(expense_message("/lend Вася 100 @revolut", 85)); // валюта не названа — из кошелька (USD)
    // Заём «Вася · USD» убрали, остался «Вася · RUB» — выбор заново, без записи.
    h.set_debts(debts_report({debt_cp("cp-1", "Вася", {debt_row("d-2", "Вася · RUB", "₽", "-200.00")})}));
    h.bot->handle(press("dt:85:ok"));
    CHECK(h.wallet.calls.empty());
    CHECK(contains(h.tg.answers.back().text, "Заём архивировали или удалили"));
    CHECK(h.tg.answers.back().alert);
    // Новый заём в рублях, а «Revolut» — в долларах: кошелёк просят выбрать заново.
    CHECK(contains(h.tg.edits.back().text, "Заём «Вася · RUB» — в RUB"));
}

TEST(debt_save_repay_after_balance_closed_does_not_write) {
    DebtHarness h;
    h.bot->handle(expense_message("/repay Анна 20 @revolut", 86));
    // На телефоне остаток погасили.
    h.set_debts(debts_report({debt_cp("cp-3", "Анна", {debt_row("d-5", "Анна · USD", "$", "0.00")})}));
    h.bot->handle(press("dt:86:ok"));
    CHECK(h.wallet.calls.empty());
    CHECK(contains(h.tg.edits.back().text, "Долг уже закрыт — вернуть нечего."));
    CHECK(contains(h.tg.answers.back().text, "Долг уже закрыт — вернуть нечего."));
}

TEST(debt_save_repay_after_sign_flipped_recalculates_direction) {
    DebtHarness h;
    h.bot->handle(expense_message("/repay Анна 20 @revolut", 87));
    CHECK(contains(h.last_reply(), "Вернули: Анна"));
    // Остаток стал отрицательным (я теперь должен Анне) — направление другое, пишем только после нового «✓».
    h.set_debts(debts_report({debt_cp("cp-3", "Анна", {debt_row("d-5", "Анна · USD", "$", "-10.00")})}));
    h.bot->handle(press("dt:87:ok"));
    CHECK(h.wallet.calls.empty());
    CHECK(contains(h.tg.edits.back().text, "Вернул: Анна · USD"));
    CHECK(contains(h.tg.answers.back().text, "Остаток изменился"));
    h.bot->handle(press("dt:87:ok"));
    REQUIRE(h.wallet.calls.size() == 1u);
    CHECK_EQ(h.wallet.calls[0].first.wallet_uuid, std::string("w-2"));
    CHECK_EQ(h.wallet.calls[0].first.category_uuid, std::string("d-5"));
}

TEST(debt_save_unavailable_retries_same_batch_without_recheck) {
    DebtHarness h;
    h.bot->handle(expense_message("/lend Вася 100 usd @revolut", 88));
    h.wallet.next = push_result(wallet::PushResult::Status::Unavailable);
    h.bot->handle(press("dt:88:ok"));
    REQUIRE(h.wallet.calls.size() == 1u);
    CHECK(contains(h.tg.edits.back().text, "возможно, операция уже записана"));
    CHECK(contains(buttons(h.tg.edits.back().keyboard), "✓ Проверить ещё раз=dt:88:ok"));
    // Правка закрыта до проверки.
    h.bot->handle(press("dt:88:we"));
    CHECK(contains(h.tg.answers.back().text, "Сначала проверьте"));

    // Повтор — тем же батчем и той же операцией; справочники заново не сверяются.
    std::size_t debts_calls = count_calls(h.reports, "/api/reports/debts");
    h.wallet.next = push_result(wallet::PushResult::Status::Ok);
    h.bot->handle(press("dt:88:ok"));
    REQUIRE(h.wallet.calls.size() == 2u);
    CHECK_EQ(h.wallet.calls[1].first.batch_id, h.wallet.calls[0].first.batch_id);
    CHECK_EQ(h.wallet.calls[1].first.op_uuid, h.wallet.calls[0].first.op_uuid);
    CHECK(contains(h.tg.edits.back().text, "✓ Записано: дал Вася · USD"));
    CHECK_EQ(count_calls(h.reports, "/api/reports/debts"), debts_calls + 1u); // только остаток после записи
}

TEST(debt_batch_differs_from_expense_batch_of_same_update) {
    DebtHarness h;
    h.bot->handle(expense_message("/lend Вася 100 usd @revolut", 89));
    h.bot->handle(press("dt:89:ok"));
    h.bot->handle(expense_message("350 продукты", 89)); // тот же update_id — другое пространство имён
    h.bot->handle(press("89:ok", 101));
    REQUIRE(h.wallet.calls.size() == 2u);
    CHECK(h.wallet.calls[0].first.batch_id != h.wallet.calls[1].first.batch_id);
    CHECK(h.wallet.calls[0].first.op_uuid != h.wallet.calls[1].first.op_uuid);
}

TEST(debt_save_reader_and_rejected_give_up) {
    DebtHarness reader;
    reader.bot->handle(expense_message("/lend Вася 100 usd @revolut", 90));
    reader.wallet.next = push_result(wallet::PushResult::Status::Reader);
    reader.bot->handle(press("dt:90:ok"));
    CHECK(contains(reader.tg.edits.back().text, "роль «читатель»"));
    reader.bot->handle(press("dt:90:ok"));
    CHECK_EQ(reader.wallet.calls.size(), 1u); // черновик выброшен

    DebtHarness rejected;
    rejected.bot->handle(expense_message("/lend Вася 100 usd @revolut", 91));
    rejected.wallet.next = push_result(wallet::PushResult::Status::Rejected);
    rejected.bot->handle(press("dt:91:ok"));
    CHECK(contains(rejected.tg.edits.back().text, "ошибка сервиса, внесите операцию в приложении"));

    DebtHarness missing;
    missing.bot->handle(expense_message("/lend Вася 100 usd @revolut", 92));
    missing.wallet.next = push_result(wallet::PushResult::Status::MissingReference);
    missing.bot->handle(press("dt:92:ok"));
    CHECK(contains(missing.tg.edits.back().text, "удалили в приложении"));
}

TEST(debt_command_errors_use_expense_texts) {
    DebtHarness h;
    h.bot->handle(private_message("/lend Вася 100 31.02"));
    CHECK(!h.last_reply().empty());
    CHECK(h.last_reply() != std::string("Использование: /lend <кому> <сумма> [валюта] [@кошелёк] [дата] [// комментарий]"));
    h.bot->handle(private_message("/lend Вася 0"));
    CHECK(h.wallet.calls.empty());

    // Знаков после запятой больше, чем у рубля.
    h.bot->handle(private_message("/lend Пётр 1,005 @наличные"));
    CHECK(h.wallet.calls.empty());
}

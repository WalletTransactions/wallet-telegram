// Долги (debts.hpp): отчёт, формат строк, разбор /lend /borrow /repay, выбор
// займа и кошелька, расчёт остатка — чистые функции, без сети.
#include "debts.hpp"

#include "callback.hpp"
#include "test_framework.hpp"

using nlohmann::json;

namespace {

json account_row(const std::string& uuid, const std::string& name, const std::string& symbol,
                 const std::string& balance, const std::string& due = "", bool archived = false) {
    return {{"account_uuid", uuid},   {"account_name", name}, {"is_archived", archived},
            {"currency_uuid", "c-x"}, {"symbol", symbol},     {"precision", "2"},
            {"due_date", due.empty() ? json(nullptr) : json(due)},
            {"comment", ""},          {"balance_from", "0"},  {"inflow", "0"},
            {"outflow", "0"},         {"balance_to", balance}, {"balance_to_eq", nullptr},
            {"inflow_eq", nullptr},   {"outflow_eq", nullptr}};
}

json counterparty(const std::string& uuid, const std::string& name, std::vector<json> rows) {
    return {{"counterparty_uuid", uuid}, {"name", name}, {"is_archived", false},
            {"balance_eq", nullptr},     {"incomplete", false}, {"accounts", rows}};
}

json report_json(std::vector<json> cps, const std::string& receivable = "100", const std::string& payable = "30",
                 bool incomplete = false) {
    return {{"counterparties", cps}, {"receivable_eq", receivable}, {"payable_eq", payable},
            {"balance_eq", "70"},    {"incomplete", incomplete},    {"eq_currency_uuid", "c-rub"}};
}

// «Вася · USD» +100 до 31.12.2026 и «Пётр · EUR» −30.
debts::Report sample_report() {
    return *debts::parse_report(report_json({
        counterparty("cp-1", "Вася", {account_row("d-1", "Вася · USD", "$", "100.00", "2026-12-31")}),
        counterparty("cp-2", "Пётр", {account_row("d-2", "Пётр · EUR", "€", "-30.00")}),
    }));
}

const debts::Eq kRub{2, "₽"};

// Сумма так, как её показывает бот: неразрывные пробелы, запятая.
std::string money(const std::string& amount, const std::string& symbol) {
    return text::format_amount(amount, "2", symbol);
}

parser::Names names() {
    parser::Names n;
    n.wallets = {"Наличные", "Тинькофф"};
    n.currencies = {{"RUB", "₽"}, {"USD", "$"}};
    return n;
}

const parser::Now kNow{"2026-09-21", "17:13:00"};

debts::Loan loan(const std::string& uuid, const std::string& name, const std::string& iso, const std::string& balance,
                 const std::string& due = "") {
    debts::Loan l;
    l.uuid = uuid;
    l.name = name;
    l.iso_code = iso;
    l.symbol = iso == "USD" ? "$" : (iso == "EUR" ? "€" : "₽");
    l.balance = balance;
    l.due_date = due;
    return l;
}

// Кошельки пользователя: Наличные (RUB), Тинькофф (RUB), Revolut (USD).
std::vector<resolver::Wallet> wallets() {
    return {{"w-1", "Наличные", "RUB", "₽", 2}, {"w-2", "Тинькофф", "RUB", "₽", 2}, {"w-3", "Revolut", "USD", "$", 2}};
}

debts::Data data(debts::Kind kind, const std::string& args, std::vector<debts::Loan> loans,
                 const std::string& default_wallet = "w-1") {
    debts::Parsed p = debts::parse_command(args, names(), kNow);
    debts::Data d;
    d.kind = kind;
    d.counterparty_uuid = "cp-1";
    d.counterparty_name = "Вася";
    d.expense = p.expense;
    d.loans = std::move(loans);
    d.wallets = wallets();
    debts::pick_wallet(d, default_wallet);
    return d;
}

} // namespace

TEST(debts_parse_report_and_rows) {
    debts::Report r = sample_report();
    REQUIRE(r.counterparties.size() == 2u);
    CHECK_EQ(r.counterparties[0].name, std::string("Вася"));
    CHECK_EQ(r.counterparties[0].rows[0].due_date, std::string("2026-12-31"));
    CHECK_EQ(r.receivable_eq, std::string("100"));
    CHECK(!debts::parse_report(json::object()).has_value());
    CHECK(!debts::parse_report(json::array()).has_value());

    // Нарочно с неразрывным узким пробелом — так format_amount делит тысячи.
    CHECK_EQ(debts::format_row(r.counterparties[0].rows[0]),
             "Вася · USD: " + money("100", "$") + " — мне должны, до 31.12.2026");
    CHECK_EQ(debts::format_row(r.counterparties[1].rows[0]), "Пётр · EUR: " + money("30", "€") + " — я должен");
}

TEST(debts_list_shows_blocks_and_totals) {
    std::string out = debts::render_list(sample_report(), kRub);
    CHECK(out.find("Долги:") == 0u);
    CHECK(out.find("Вася\n• Вася · USD: " + money("100", "$") + " — мне должны, до 31.12.2026") != std::string::npos);
    CHECK(out.find("Пётр\n• Пётр · EUR: " + money("30", "€") + " — я должен") != std::string::npos);
    CHECK(out.find("Мне должны: " + money("100", "₽") + " · Я должен: " + money("30", "₽")) != std::string::npos);
    CHECK(out.find("без учёта") == std::string::npos);
}

TEST(debts_list_two_loans_same_currency_and_closed_hidden) {
    auto r = *debts::parse_report(report_json({counterparty(
        "cp-1", "Вася",
        {account_row("d-1", "Вася · USD", "$", "100.00", "2026-12-31"),
         account_row("d-2", "Вася · USD · 2", "$", "50.00", "2027-01-15"),
         account_row("d-3", "Вася · EUR", "€", "0.00"),
         account_row("d-4", "Вася · GBP", "£", "0", "", /*archived=*/true)})}));
    std::string out = debts::render_list(r, kRub);
    CHECK(out.find("Вася · USD: " + money("100", "$") + " — мне должны, до 31.12.2026") != std::string::npos);
    CHECK(out.find("Вася · USD · 2: " + money("50", "$") + " — мне должны, до 15.01.2027") != std::string::npos);
    CHECK(out.find("Вася · EUR") == std::string::npos); // закрытый заём
    CHECK(out.find("GBP") == std::string::npos);        // архивный с нулём
}

TEST(debts_archived_nonzero_still_shown_and_empty_says_so) {
    auto shown = *debts::parse_report(
        report_json({counterparty("cp-1", "Вася", {account_row("d-1", "Вася · USD", "$", "5.00", "", true)})}));
    CHECK(debts::any_visible(shown));

    auto none = *debts::parse_report(
        report_json({counterparty("cp-1", "Вася", {account_row("d-1", "Вася · USD", "$", "0.00")})}, "0", "0"));
    CHECK(!debts::any_visible(none));
    CHECK_EQ(debts::render_list(none, kRub), std::string("Долгов нет."));
    CHECK_EQ(debts::render_list(*debts::parse_report(report_json({}, "0", "0")), kRub), std::string("Долгов нет."));
    CHECK_EQ(debts::wallets_line(none, kRub), std::string(""));
}

TEST(debts_totals_mark_missing_rates) {
    auto r = *debts::parse_report(report_json(
        {counterparty("cp-1", "Вася", {account_row("d-1", "Вася · USD", "$", "100.00")})}, "100", "30", true));
    CHECK_EQ(debts::totals_line(r, kRub),
             "Мне должны: " + money("100", "₽") + " · Я должен: " + money("30", "₽") + " (без учёта кошельков без курса)");
    CHECK_EQ(debts::wallets_line(r, kRub),
             "Долги: мне должны " + money("100", "₽") + " · я должен " + money("30", "₽") + " — /debts");
}

TEST(debts_counterparty_matching) {
    debts::Report r = *debts::parse_report(report_json({
        counterparty("cp-1", "Василиса", {account_row("d-1", "Василиса · USD", "$", "1.00")}),
        counterparty("cp-2", "Вася", {account_row("d-2", "Вася · USD", "$", "2.00")}),
        counterparty("cp-3", "Вера", {account_row("d-3", "Вера · USD", "$", "3.00")}),
        counterparty("cp-4", "Ёжик", {account_row("d-4", "Ёжик · USD", "$", "4.00")}),
    }));
    using K = text::Match::Kind;
    CHECK(debts::match_counterparty("вася", r).kind == K::Found); // точное важнее префикса
    CHECK_EQ(debts::match_counterparty("вася", r).found.uuid, std::string("cp-2"));
    CHECK_EQ(debts::match_counterparty("васил", r).found.uuid, std::string("cp-1"));
    CHECK_EQ(debts::match_counterparty("ежик", r).found.uuid, std::string("cp-4")); // ё = е
    auto amb = debts::match_counterparty("в", r);
    CHECK(amb.kind == K::Ambiguous);
    CHECK_EQ(amb.candidates.size(), 3u);
    CHECK(debts::match_counterparty("коля", r).kind == K::NotFound);
}

TEST(debts_decimal_helpers) {
    CHECK_EQ(debts::sign_of("100.00"), 1);
    CHECK_EQ(debts::sign_of("-0.01"), -1);
    CHECK_EQ(debts::sign_of("0.00"), 0);
    CHECK_EQ(debts::sign_of("-0.00"), 0);
    CHECK_EQ(debts::sign_of("abc"), 0);
    CHECK_EQ(debts::sign_of(""), 0);
    CHECK_EQ(debts::abs_decimal("-12.50"), std::string("12.50"));
    CHECK_EQ(debts::abs_decimal("12.50"), std::string("12.50"));

    // Лента: растёт — перевод в долговой кошелёк, падает — из него.
    CHECK_EQ(debts::apply_delta("100.00", "5000", true, 2), std::string("5100.00"));
    CHECK_EQ(debts::apply_delta("100.00", "40", false, 2), std::string("60.00"));
    CHECK_EQ(debts::apply_delta("-100.00", "40", true, 2), std::string("-60.00"));
    CHECK_EQ(debts::apply_delta("0", "0.1", true, 2), std::string("0.10"));
    CHECK_EQ(debts::apply_delta("0.30", "0.1", false, 2), std::string("0.20")); // без double: 0.3 - 0.1 ровно
    CHECK_EQ(debts::apply_delta("40.00", "40", false, 2), std::string("0.00"));
    CHECK_EQ(debts::apply_delta("1.005", "0", true, 2), std::string("1.01"));
    CHECK_EQ(debts::apply_delta("мусор", "1", true, 2), std::string("мусор")); // не число — как было
}

// Диапазон сумм: на платформах без __int128 (ARMv6/ARMv7, контур на Raspberry Pi 1 B)
// деньги считаются в int64_t (целая часть до ~9,2·10^10), иначе — в __int128 (до 2^100).
// Условие то же, что в debts.cpp; WALLET_TELEGRAM_NO_INT128 включает запасной путь на x86.
#if defined(__SIZEOF_INT128__) && !defined(WALLET_TELEGRAM_NO_INT128)
constexpr bool kWideInt128 = true;
#else
constexpr bool kWideInt128 = false;
#endif

TEST(debts_decimal_large_amounts) {
    // Общий диапазон обоих путей: десятки миллиардов с копейками считаются точно.
    CHECK_EQ(debts::sign_of("90000000000.50"), 1);
    CHECK_EQ(debts::sign_of("-90000000000.50"), -1);
    CHECK_EQ(debts::apply_delta("90000000000.50", "0.50", true, 2), std::string("90000000001.00"));
    CHECK_EQ(debts::apply_delta("-90000000000.50", "0.50", true, 2), std::string("-90000000000.00"));
    CHECK_EQ(debts::apply_delta("90000000000.00", "90000000000.00", false, 2), std::string("0.00"));

    // Сверх запасного диапазона: на int64 — «не число» (баланс не меняем), на __int128 считается.
    CHECK_EQ(debts::sign_of("92233720368"), kWideInt128 ? 1 : 0);
    CHECK_EQ(debts::apply_delta("92233720367", "92233720367", true, 2),
             kWideInt128 ? std::string("184467440734.00") : std::string("92233720367"));
    // Число длиннее обоих пределов (10^31 > 2^100): «не число», баланс не меняется на любом пути.
    CHECK_EQ(debts::apply_delta("1", "10000000000000000000000000000000", true, 2), std::string("1"));
}

TEST(debts_parse_command_basic) {
    auto p = debts::parse_command("Вася 5000 @наличные вчера // на такси", names(), kNow);
    REQUIRE(p.status == debts::Parsed::Status::Ok);
    CHECK_EQ(p.counterparty, std::string("Вася"));
    CHECK_EQ(p.expense.amount, std::string("5000"));
    CHECK_EQ(p.expense.wallet, std::string("наличные"));
    CHECK_EQ(p.expense.comment, std::string("на такси"));
    CHECK_EQ(p.expense.datetime.substr(0, 10), std::string("2026-09-20"));
    CHECK(p.expense.category.empty());

    auto cur = debts::parse_command("Иван Петров 1200,50 usd", names(), kNow);
    REQUIRE(cur.status == debts::Parsed::Status::Ok);
    CHECK_EQ(cur.counterparty, std::string("Иван Петров")); // имя из нескольких слов
    CHECK_EQ(cur.expense.amount, std::string("1200.5"));
    CHECK_EQ(cur.expense.currency_hint, std::string("USD"));

    auto sym = debts::parse_command("Вася $12", names(), kNow);
    REQUIRE(sym.status == debts::Parsed::Status::Ok);
    CHECK_EQ(sym.expense.currency_hint, std::string("USD"));
}

TEST(debts_parse_command_counterparty_with_digits) {
    auto p = debts::parse_command("Иван 2 5000", names(), kNow);
    REQUIRE(p.status == debts::Parsed::Status::Ok);
    CHECK_EQ(p.counterparty, std::string("Иван 2"));
    CHECK_EQ(p.expense.amount, std::string("5000"));
}

TEST(debts_parse_command_usage_and_errors) {
    CHECK(debts::parse_command("", names(), kNow).status == debts::Parsed::Status::Usage);
    CHECK(debts::parse_command("Вася", names(), kNow).status == debts::Parsed::Status::Usage);
    CHECK(debts::parse_command("5000", names(), kNow).status == debts::Parsed::Status::Usage); // нет контрагента
    CHECK(debts::parse_command("Вася на такси", names(), kNow).status == debts::Parsed::Status::Usage);
    // Сумма после «//» — уже комментарий.
    CHECK(debts::parse_command("Вася // 5000 дал", names(), kNow).status == debts::Parsed::Status::Usage);
    // Категории у долга нет: слова после суммы — не наш формат.
    CHECK(debts::parse_command("Вася 100 такси", names(), kNow).status == debts::Parsed::Status::Usage);

    auto bad_date = debts::parse_command("Вася 100 31.02", names(), kNow);
    REQUIRE(bad_date.status == debts::Parsed::Status::Error);
    CHECK(bad_date.reason == parser::ParseError::Reason::BadDate);
    auto zero = debts::parse_command("Вася 0", names(), kNow);
    REQUIRE(zero.status == debts::Parsed::Status::Error);
    CHECK(zero.reason == parser::ParseError::Reason::ZeroAmount);
}

TEST(debts_has_amount_candidate_is_cheap_precheck) {
    CHECK(debts::has_amount_candidate("Вася 5000"));
    CHECK(debts::has_amount_candidate("Вася $5"));
    CHECK(debts::has_amount_candidate("Вася €5"));
    CHECK(!debts::has_amount_candidate("Вася"));
    CHECK(!debts::has_amount_candidate(""));
    CHECK(!debts::has_amount_candidate("5000"));
    CHECK(!debts::has_amount_candidate("Вася // 5000"));
    CHECK_EQ(debts::usage(debts::Kind::Lend),
             std::string("Использование: /lend <кому> <сумма> [валюта] [@кошелёк] [дата] [// комментарий]"));
    CHECK(debts::usage(debts::Kind::Borrow).find("<у кого>") != std::string::npos);
    CHECK(debts::usage(debts::Kind::Repay).find("/repay <кто>") != std::string::npos);
}

TEST(debts_loans_of_uses_refs_and_skips_archived) {
    auto report = *debts::parse_report(report_json({counterparty(
        "cp-1", "Вася",
        {account_row("d-1", "Вася · USD", "$", "100.00", "2026-12-31"), account_row("d-2", "Вася · EUR", "€", "5.00"),
         account_row("d-3", "Вася · GBP", "£", "9.00", "", true), account_row("d-4", "Без справочника", "$", "1.00")})}));
    std::vector<debts::AccountRef> refs = {
        {"d-1", "Вася · USD", "USD", "$", 2, false, "cp-1"},
        {"d-2", "Вася · EUR", "EUR", "€", 2, false, "cp-1"},
        {"d-3", "Вася · GBP", "GBP", "£", 2, true, "cp-1"},
    };
    auto loans = debts::loans_of(report, "cp-1", refs);
    REQUIRE(loans.size() == 2u);
    CHECK_EQ(loans[0].iso_code, std::string("USD"));
    CHECK_EQ(loans[0].due_date, std::string("2026-12-31"));
    CHECK_EQ(loans[1].uuid, std::string("d-2"));
    CHECK(debts::loans_of(report, "cp-other", refs).empty());
}

TEST(debts_parse_debt_accounts_second_pass) {
    json body = json::parse(R"({"accounts": [
      {"uuid": "w-1", "name": "Нал", "kind": "wallet", "is_archived": false, "iso_code": "RUB", "symbol": "₽",
       "precision": "2", "counterparty_uuid": null},
      {"uuid": "d-1", "name": "Вася · USD", "kind": "wallet", "is_archived": false, "iso_code": "USD", "symbol": "$",
       "precision": "2", "counterparty_uuid": "cp-1"},
      {"uuid": "d-2", "name": "Вася · EUR", "kind": "wallet", "is_archived": true, "iso_code": "EUR", "symbol": "€",
       "precision": "2", "counterparty_uuid": "cp-1"},
      {"uuid": "c-1", "name": "Продукты", "kind": "category", "system_kind": 0}
    ]})");
    auto refs = debts::parse_debt_accounts(body);
    REQUIRE(refs.size() == 2u);
    CHECK_EQ(refs[0].uuid, std::string("d-1"));
    CHECK_EQ(refs[0].iso_code, std::string("USD"));
    CHECK_EQ(refs[0].counterparty_uuid, std::string("cp-1"));
    CHECK(refs[1].archived);
    // Обычный resolver по-прежнему долговых кошельков не видит.
    auto acc = resolver::parse_accounts(body);
    REQUIRE(acc.wallets.size() == 1u);
    CHECK_EQ(acc.wallets[0].uuid, std::string("w-1"));
}

TEST(debts_advance_single_loan_goes_to_card) {
    auto d = data(debts::Kind::Lend, "Вася 5000 usd @revolut", {loan("d-1", "Вася · USD", "USD", "100.00")});
    std::string iso;
    REQUIRE(debts::advance(d, &iso) == debts::Advance::Ready);
    CHECK(d.step == debts::Data::Step::Card);
    CHECK_EQ(debts::chosen_loan(d)->uuid, std::string("d-1"));
    CHECK_EQ(debts::chosen_wallet(d)->name, std::string("Revolut"));
    CHECK(debts::to_debt(d));
}

TEST(debts_advance_two_loans_same_currency_asks) {
    auto d = data(debts::Kind::Lend, "Вася 100 @наличные",
                  {loan("d-1", "Вася · RUB", "RUB", "100.00", "2026-12-31"), loan("d-2", "Вася · RUB · 2", "RUB", "50.00")});
    std::string iso;
    REQUIRE(debts::advance(d, &iso) == debts::Advance::Ready);
    CHECK(d.step == debts::Data::Step::Loan);
    CHECK_EQ(d.loan_candidates.size(), 2u);
    CHECK(!d.loan.has_value());

    // Выбор кнопкой — дальше карточка.
    d.loan = 1;
    REQUIRE(debts::advance(d, &iso) == debts::Advance::Ready);
    CHECK(d.step == debts::Data::Step::Card);

    auto asked = data(debts::Kind::Lend, "Вася 100 @наличные",
                      {loan("d-1", "Вася · RUB", "RUB", "100.00", "2026-12-31"), loan("d-2", "Вася · RUB · 2", "RUB", "50.00")});
    debts::advance(asked, &iso);
    auto m = debts::render(asked, "7", "2026-09-21", "2026-09-20");
    REQUIRE(m.keyboard.size() == 3u); // два займа + «Не записывать»
    CHECK_EQ(m.keyboard[0][0].text, "Вася · RUB (" + money("100", "₽") + ", до 31.12.2026)");
    CHECK_EQ(m.keyboard[1][0].text, "Вася · RUB · 2 (" + money("50", "₽") + ")");
    CHECK_EQ(m.keyboard[0][0].data, std::string("dt:7:l:0"));
}

TEST(debts_advance_no_loan_in_currency) {
    auto d = data(debts::Kind::Lend, "Вася 100 usd", {loan("d-1", "Вася · RUB", "RUB", "100.00")});
    std::string iso;
    CHECK(debts::advance(d, &iso) == debts::Advance::NoLoan);
    CHECK_EQ(iso, std::string("USD"));

    auto none = data(debts::Kind::Lend, "Вася 100", {});
    CHECK(debts::advance(none, &iso) == debts::Advance::NoLoan);
    CHECK_EQ(iso, std::string("RUB")); // валюта кошелька по умолчанию
}

TEST(debts_advance_other_currency_loan_asks_for_wallet_in_loan_currency) {
    // Кошелёк по умолчанию в рублях, заём в долларах, валюта не названа.
    auto d = data(debts::Kind::Lend, "Вася 100", {loan("d-1", "Вася · USD", "USD", "100.00")});
    std::string iso;
    REQUIRE(debts::advance(d, &iso) == debts::Advance::Ready);
    CHECK(d.step == debts::Data::Step::Wallet);
    CHECK(d.wallet_why == debts::Data::WalletWhy::CurrencyMismatch);
    REQUIRE(d.wallet_candidates.size() == 1u);
    CHECK_EQ(d.wallets[d.wallet_candidates[0]].name, std::string("Revolut"));
    CHECK(!d.wallet.has_value());

    // Нужной валюты у пользователя нет вовсе.
    auto lone = data(debts::Kind::Lend, "Вася 100", {loan("d-1", "Вася · EUR", "EUR", "10.00")});
    CHECK(debts::advance(lone, &iso) == debts::Advance::NoWalletInCurrency);
    CHECK_EQ(iso, std::string("EUR"));
}

TEST(debts_advance_wallet_questions) {
    // Кошелька по умолчанию нет, в валюте займа два кошелька — спрашиваем.
    auto d = data(debts::Kind::Lend, "Вася 100", {loan("d-1", "Вася · RUB", "RUB", "1.00")}, /*default=*/"");
    std::string iso;
    REQUIRE(debts::advance(d, &iso) == debts::Advance::Ready);
    CHECK(d.step == debts::Data::Step::Wallet);
    CHECK(d.wallet_why == debts::Data::WalletWhy::NotGiven);
    CHECK_EQ(d.wallet_candidates.size(), 2u);

    // Кошелёк в валюте займа один — берётся сам.
    auto one = data(debts::Kind::Lend, "Вася 100 usd", {loan("d-1", "Вася · USD", "USD", "1.00")}, "");
    REQUIRE(debts::advance(one, &iso) == debts::Advance::Ready);
    CHECK(one.step == debts::Data::Step::Card);
    CHECK_EQ(debts::chosen_wallet(one)->name, std::string("Revolut"));

    // «@имя» не нашлось — спрашиваем.
    auto missing = data(debts::Kind::Lend, "Вася 100 @сундук", {loan("d-1", "Вася · RUB", "RUB", "1.00")});
    REQUIRE(debts::advance(missing, &iso) == debts::Advance::Ready);
    CHECK(missing.wallet_why == debts::Data::WalletWhy::NotFound);
    CHECK(missing.step == debts::Data::Step::Wallet);
}

TEST(debts_advance_precision) {
    auto d = data(debts::Kind::Lend, "Вася 1,005", {loan("d-1", "Вася · RUB", "RUB", "1.00")});
    std::string iso;
    CHECK(debts::advance(d, &iso) == debts::Advance::Precision);
}

TEST(debts_repay_direction_follows_balance_sign) {
    std::string iso;
    // Мне должны (+100): возврат — из долгового кошелька в мой.
    auto plus = data(debts::Kind::Repay, "Вася 40", {loan("d-1", "Вася · RUB", "RUB", "100.00")});
    REQUIRE(debts::advance(plus, &iso) == debts::Advance::Ready);
    CHECK(!debts::to_debt(plus));
    CHECK_EQ(debts::verb(plus, false), std::string("Вернули"));
    // Я должен (−100): я возвращаю — из моего кошелька в долговой.
    auto minus = data(debts::Kind::Repay, "Вася 40", {loan("d-1", "Вася · RUB", "RUB", "-100.00")});
    REQUIRE(debts::advance(minus, &iso) == debts::Advance::Ready);
    CHECK(debts::to_debt(minus));
    CHECK_EQ(debts::verb(minus, false), std::string("Вернул"));
    // Нулевой остаток — вернуть нечего.
    auto zero = data(debts::Kind::Repay, "Вася 10", {loan("d-1", "Вася · RUB", "RUB", "0.00")});
    CHECK(debts::advance(zero, &iso) == debts::Advance::NothingToRepay);

    // /lend и /borrow от знака не зависят.
    auto lend = data(debts::Kind::Lend, "Вася 1", {loan("d-1", "Вася · RUB", "RUB", "-100.00")});
    debts::advance(lend, &iso);
    CHECK(debts::to_debt(lend));
    auto borrow = data(debts::Kind::Borrow, "Вася 1", {loan("d-1", "Вася · RUB", "RUB", "100.00")});
    debts::advance(borrow, &iso);
    CHECK(!debts::to_debt(borrow));
}

TEST(debts_card_texts) {
    std::string iso;
    auto d = data(debts::Kind::Lend, "Вася 5000 @наличные вчера // на такси", {loan("d-1", "Вася · RUB", "RUB", "0")});
    REQUIRE(debts::advance(d, &iso) == debts::Advance::Ready);
    CHECK_EQ(debts::summary(d, "2026-09-21", "2026-09-20"),
             "Дал: Вася · RUB, " + money("5000", "₽") + ", из «Наличные», вчера — на такси");

    auto m = debts::render(d, "9", "2026-09-21", "2026-09-20");
    CHECK(m.text.find("Понял так: Дал: Вася · RUB") == 0u);
    CHECK(m.text.find("Записать?") != std::string::npos);
    REQUIRE(m.keyboard.size() == 3u);
    CHECK_EQ(m.keyboard[0][0].text, std::string("✓ Записать"));
    CHECK_EQ(m.keyboard[0][0].data, std::string("dt:9:ok"));
    CHECK_EQ(m.keyboard[1][0].data, std::string("dt:9:we"));
    CHECK_EQ(m.keyboard[2][0].data, std::string("dt:9:x"));

    auto borrow = data(debts::Kind::Borrow, "Вася 100 @наличные", {loan("d-1", "Вася · RUB", "RUB", "0")});
    debts::advance(borrow, &iso);
    CHECK(debts::summary(borrow, "2026-09-21", "2026-09-20").find("Взял: Вася · RUB, " + money("100", "₽") + ", на «Наличные», сегодня") ==
          0u);

    d.attempted = true;
    auto retry = debts::render(d, "9", "2026-09-21", "2026-09-20");
    REQUIRE(retry.keyboard.size() == 1u);
    CHECK_EQ(retry.keyboard[0][0].text, std::string("✓ Проверить ещё раз"));

    d.attempted = false;
    d.step = debts::Data::Step::Done;
    d.done_text = "Остаток: " + debts::balance_text(d.loans[0], "5000.00") + ".";
    auto done = debts::render(d, "9", "2026-09-21", "2026-09-20");
    CHECK_EQ(done.text, "✓ Записано: дал Вася · RUB " + money("5000", "₽") + ". Остаток: " + money("5000", "₽") + " — мне должны.");
    CHECK(done.keyboard.empty());
    CHECK_EQ(debts::balance_text(d.loans[0], "-12.50"), money("12.50", "₽") + " — я должен");
    CHECK_EQ(debts::balance_text(d.loans[0], "0.00"), money("0", "₽") + " — долг закрыт");
}

TEST(debts_wallet_question_texts) {
    std::string iso;
    auto d = data(debts::Kind::Lend, "Вася 100", {loan("d-1", "Вася · USD", "USD", "1.00")});
    REQUIRE(debts::advance(d, &iso) == debts::Advance::Ready);
    auto m = debts::render(d, "5", "2026-09-21", "2026-09-20");
    CHECK(m.text.find("Заём «Вася · USD» — в USD") != std::string::npos);
    CHECK(m.text.find("Конвертации нет") != std::string::npos);
    REQUIRE(m.keyboard.size() == 2u); // кошелёк + «Не записывать»
    CHECK_EQ(m.keyboard[0][0].text, std::string("Revolut · $"));
    CHECK_EQ(m.keyboard[0][0].data, std::string("dt:5:w:2"));
}

TEST(debts_callback_strict_format) {
    using callback::DebtKind;
    CHECK_EQ(callback::make_debt("42", DebtKind::PickLoan, 3), std::string("dt:42:l:3"));
    CHECK_EQ(callback::make_debt("42", DebtKind::PickWallet, 1), std::string("dt:42:w:1"));
    CHECK_EQ(callback::make_debt("42", DebtKind::EditWallet), std::string("dt:42:we"));
    CHECK_EQ(callback::make_debt("42", DebtKind::Cancel, 9), std::string("dt:42:x")); // число только у l/w
    CHECK_EQ(callback::make_debt("42", DebtKind::Save), std::string("dt:42:ok"));

    for (DebtKind k : {DebtKind::PickLoan, DebtKind::PickWallet, DebtKind::EditWallet, DebtKind::Cancel, DebtKind::Save}) {
        auto a = callback::parse_debt(callback::make_debt("42", k, 7));
        REQUIRE(a.has_value());
        CHECK_EQ(a->draft_id, std::string("42"));
        CHECK(a->kind == k);
    }
    CHECK_EQ(callback::parse_debt("dt:42:l:12")->number, 12);
    CHECK(callback::is_debt("dt:1:ok"));
    CHECK(!callback::is_debt("1:ok"));
    CHECK(!callback::parse("dt:42:ok").has_value()); // кнопки трат долговую не принимают

    for (const char* bad : {"", "dt:", "dt:42", "dt:42:", "dt:42:zz", "dt:42:l", "dt:42:l:", "dt:42:l:abc", "dt:42:l:1000",
                            "dt:42:x:1", "dt:42:l:1:2", "dt:ab:x", "dt:123456789012345678901:x", "42:ok", "dt:42:OK"}) {
        if (callback::parse_debt(bad).has_value()) {
            ::testing::report_failure(std::string("parse_debt(\"") + bad + "\") should fail", __FILE__, __LINE__);
        }
    }
    std::string longest = callback::make_debt("18446744073709551615", DebtKind::PickLoan, 999);
    CHECK(longest.size() <= telegram::kMaxCallbackDataBytes);
}

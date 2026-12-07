// Долги в боте (openspec change telegram-debts): чтение отчёта «Долги»,
// разбор /lend /borrow /repay, выбор долгового кошелька и черновик долговой
// операции. Чистые функции без сети и базы — таблицы тестов в
// tests/test_debts.cpp; хождение в сервисы — в Bot.
//
// Долг в леджере — обычный кошелёк с живой строкой account_debt. Выдача и
// возврат — обычный перевод «кошелёк ↔ долговой кошелёк»; знак остатка
// долгового кошелька: «+» — мне должны, «−» — я должен.
#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "expense/resolver.hpp"
#include "expense/strict.hpp"
#include "expense/text.hpp"
#include "nlohmann/json.hpp"
#include "telegram_client.hpp"

namespace debts {

// --- Долговые кошельки из GET /api/reports/accounts (design D1) ------------

// resolver::parse_accounts долговые кошельки отбрасывает (они не для трат), а
// боту для записи нужны их ISO-код и архивность: тот же ответ разбирается
// вторым проходом.
struct AccountRef {
    std::string uuid;
    std::string name;
    std::string iso_code;
    std::string symbol;
    int precision = 2;
    bool archived = false;
    std::string counterparty_uuid;
};
std::vector<AccountRef> parse_debt_accounts(const nlohmann::json& accounts_body);

// --- Отчёт «Долги» (GET /api/reports/debts) --------------------------------

struct Row {
    std::string account_uuid;
    std::string name;
    std::string symbol;
    int precision = 2;
    bool archived = false;
    std::string due_date; // "YYYY-MM-DD", пусто — срок не задан
    std::string balance;  // balance_to: «+» — мне должны
};

struct Counterparty {
    std::string uuid;
    std::string name;
    std::vector<Row> rows;
};

struct Report {
    std::vector<Counterparty> counterparties;
    std::string receivable_eq; // «Мне должны» в валюте эквивалента
    std::string payable_eq;    // «Я должен» (неотрицательное)
    bool incomplete = false;   // у части кошельков нет курса
};

// nullopt — тело не похоже на отчёт.
std::optional<Report> parse_report(const nlohmann::json& body);

// Знак десятичной строки: -1, 0, 1 ("-0.00" — ноль; мусор — 0).
int sign_of(const std::string& decimal);
// Модуль десятичной строки без знака: "-12.50" -> "12.50".
std::string abs_decimal(const std::string& decimal);
// balance + (to_debt ? +amount : −amount), precision знаков после точки.
// Считает целыми, без double: деньги.
std::string apply_delta(const std::string& balance, const std::string& amount, bool to_debt, int precision);

// Строка долга в списке показывается, если остаток не нулевой (закрытый заём
// и архивный кошелёк с нулём — нет).
bool row_visible(const Row& row);
bool any_visible(const Report& report);

// Формат суммы эквивалента для итогов.
struct Eq {
    int precision = 2;
    std::string symbol;
};

// "Вася · USD: 100,00 $ — мне должны, до 31.12.2026".
std::string format_row(const Row& row);
// Ответ /debts: «Долги:», блоки по контрагентам, итоги. «Долгов нет.», если
// показывать нечего.
std::string render_list(const Report& report, const Eq& eq);
// Один контрагент: блок без итогов. «У «Вася» долгов нет.», если пусто.
std::string render_counterparty(const Counterparty& c);
// «Мне должны: X · Я должен: Y» (+ пометка про кошельки без курса).
std::string totals_line(const Report& report, const Eq& eq);
// Строка под /wallets: «Долги: мне должны X · я должен Y — /debts»; пусто,
// если долгов нет.
std::string wallets_line(const Report& report, const Eq& eq);

// Имена контрагентов — для сопоставления (регистр, ё = е, точное → префикс).
text::Match match_counterparty(const std::string& query, const Report& report);
// Контрагенты, у которых есть что показать, — для подсказок «не знаю такого».
std::vector<std::string> names_with_debts(const Report& report);

// --- Команды /lend /borrow /repay ------------------------------------------

enum class Kind { Lend, Borrow, Repay };

const char* command_name(Kind kind);
// «Использование: /lend <кому> <сумма> [валюта] [@кошелёк] [дата] [// комментарий]»
std::string usage(Kind kind);

struct Parsed {
    enum class Status { Ok, Usage, Error };
    Status status = Status::Usage;
    std::string counterparty;
    parser::ParsedExpense expense; // сумма, валюта, @кошелёк, дата, комментарий; category пуста
    parser::ParseError::Reason reason = parser::ParseError::Reason::NoAmount; // при Error
};

// Есть ли в аргументах контрагент и что-то похожее на сумму (слово с цифры
// или со знака валюты не раньше второго слова, до «//»). Дешёвая проверка
// до похода в сервисы: «/lend Вася» — строка использования без обращений.
bool has_amount_candidate(const std::string& args);

// «<контрагент> <сумма> [валюта] [@кошелёк] [дата] [// комментарий]»:
// контрагент — слова до первой подходящей суммы, остальное разбирает
// parser::parse_strict (категории нет). Не находится сумма — Usage; сумма
// есть, но дата или ноль неверны — Error с причиной.
Parsed parse_command(const std::string& args, const parser::Names& names, const parser::Now& now);

// --- Черновик --------------------------------------------------------------

// Заём контрагента: снимок на момент команды (остаток нужен для /repay и
// для карточки).
struct Loan {
    std::string uuid;
    std::string name;
    std::string iso_code;
    std::string symbol;
    int precision = 2;
    std::string balance;
    std::string due_date;
};

// Займы контрагента из отчёта: живые неархивные кошельки, для которых есть
// запись в справочнике счетов (оттуда ISO-код).
std::vector<Loan> loans_of(const Report& report, const std::string& counterparty_uuid,
                           const std::vector<AccountRef>& refs);

struct Data {
    Kind kind = Kind::Lend;
    std::string counterparty_uuid;
    std::string counterparty_name;
    parser::ParsedExpense expense;

    std::vector<Loan> loans;
    std::vector<resolver::Wallet> wallets;
    std::optional<std::size_t> loan;
    std::optional<std::size_t> wallet;

    enum class Step { Loan, Wallet, Card, Done };
    Step step = Step::Card;
    std::vector<std::size_t> loan_candidates;
    std::vector<std::size_t> wallet_candidates;
    // Почему спрашиваем кошелёк.
    enum class WalletWhy { None, NotGiven, NotFound, Ambiguous, CurrencyMismatch };
    WalletWhy wallet_why = WalletWhy::None;
    std::string wallet_mismatch_name; // «Тинькофф» — для текста CurrencyMismatch

    // Запись пробовали, исход неизвестен (таймаут, 5xx): правка закрыта,
    // повтор — только тем же батчем.
    bool attempted = false;
    // Знак остатка займа на момент карточки (для /repay): при записи
    // сверяется со свежим.
    int repay_sign = 0;
    // После записи: «Остаток: 5 000,00 $ — мне должны.»
    std::string done_text;
};

// Первичный выбор кошелька пользователя: «@имя» из команды, иначе кошелёк по
// умолчанию. Заполняет wallet / wallet_why.
void pick_wallet(Data& d, const std::string& default_wallet_uuid);

// Что мешает продолжать.
enum class Advance { Ready, NoLoan, NoWalletInCurrency, NothingToRepay, NoWallets, Precision };

// Двигает черновик к следующему шагу (заём → кошелёк → карточка) и
// выставляет step и кандидатов. need_iso — для сообщения NoLoan и
// NoWalletInCurrency.
Advance advance(Data& d, std::string* need_iso);

// «Кошелёк…» на карточке: выбор среди кошельков в валюте займа.
void ask_wallet(Data& d);

// true — перевод идёт в долговой кошелёк (его остаток растёт).
bool to_debt(const Data& d);
// Выбранное, если шаг дошёл до карточки.
const Loan* chosen_loan(const Data& d);
const resolver::Wallet* chosen_wallet(const Data& d);

// Глагол в карточке: «Дал», «Взял», «Вернули» (мне вернули), «Вернул».
std::string verb(const Data& d, bool lower);

// Карточка и вопросы. today/yesterday — "YYYY-MM-DD" в поясе пользователя.
struct Message {
    std::string text;
    telegram::Keyboard keyboard;
};
Message render(const Data& d, const std::string& draft_id, const std::string& today, const std::string& yesterday);
// «Дал: Вася · USD, 5000,00 $, из «Наличные», вчера — на такси».
std::string summary(const Data& d, const std::string& today, const std::string& yesterday);

// Текст остатка для «Остаток: …»: «5 000,00 $ — мне должны», «… — я должен»,
// «0,00 $ — долг закрыт».
std::string balance_text(const Loan& loan, const std::string& balance);

} // namespace debts

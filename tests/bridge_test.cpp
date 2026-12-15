#include "bridge/mbedtls_transport.hpp"
#include "bridge/response_assembler.hpp"
#include "bridge/slack_client.hpp"
#include "bridge/slack_protocol.hpp"
#include "bridge/text_cleaner.hpp"

#include <atomic>
#include <functional>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace {

using namespace dot_station::bridge;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

SlackMessageEvent message(std::string ts = "1700000001.000100", std::string text = "Ответ") {
    SlackMessageEvent event;
    event.channel = "C_TARGET";
    event.bot_id = "B_DOT";
    event.ts = ts;
    event.text = text;
    return event;
}

void extracts_slack_link_labels_and_drops_bare_urls() {
    require(clean_for_speech("В московском IT по данным <https://example.ru/it|SuperJob> и "
                             "<https://example.ru/form|общая форма на стажировку>. Ссылка: <https://example.ru/bare>") ==
                "В московском IT по данным SuperJob и общая форма на стажировку. Ссылка:",
            "Slack link labels must be spoken and bare URLs dropped");
    require(clean_for_speech("<http://example.test|сайт> <mailto:a@example.test|почта> "
                             "<http://example.test> <mailto:a@example.test> "
                             "<#C_TARGET|канал> <#C_TARGET> <@U_PLACEHOLDER> <other>") ==
                "сайт почта канал <other>", "token types must be handled without dropping ordinary brackets");
}

void strips_markdown_and_decodes_entities() {
    require(clean_for_speech("## Итог\n**Отчёт** &amp; `API` &lt;ok&gt;\n```cpp\nint x = 1;\n```\nГотово.") ==
                "Итог Отчёт & API <ok> Готово.", "Markdown and entities must clean in order");
    require(clean_for_speech(" \t# Заголовок\r\n__текст__ *курсив* — «чай»\t\r\n конец  ") ==
                "Заголовок текст курсив — «чай» конец", "whitespace must collapse without altering UTF-8");
    require(clean_for_speech("до```hidden```после ```не закрыт") == "до после не закрыт",
            "closed fences drop content; an unclosed fence drops only its marker");
    require(clean_for_speech("&lt;https://example.test&gt; <https://example.test|A &amp; B> &amp;lt; &unknown;") ==
                "<https://example.test> A & B &lt; &unknown;", "entities must decode once after token parsing");
    require(clean_for_speech("snake_case #tag <unfinished") == "snake_case #tag <unfinished",
            "single underscores, non-heading hashes, and unclosed brackets must survive");
    require(clean_for_speech("").empty() && clean_for_speech(" \t\r\n```code``` ** __ `").empty(),
            "empty and formatting-only messages must clean to empty");
}

void strips_wait_marker_and_detects_interim_statuses() {
    require(clean_for_speech("Проверяю выдачу [wait]") == "Проверяю выдачу",
            "wait marker must never reach TTS");
    require(clean_for_speech(" [WAIT]\tГотовлю [WaIt]\n ответ [wait] ") == "Готовлю ответ",
            "all case-insensitive wait markers must be stripped and whitespace collapsed");
    require(is_interim_status("Секунду."), "short hold-on stub must be interim");
    require(is_interim_status("Да, расскажу здесь. Уже посмотрел выдачу по Android, сейчас сверю, где ещё можно откликнуться."),
            "continuation promise within a longer reply must be interim");
    require(is_interim_status("Всё окей, но я сейчас перепроверю."),
            "promise to recheck must be interim");
    require(is_interim_status("Готовлю ответ [WAIT]"), "explicit uppercase wait marker must be interim");
    require(!is_interim_status("В Москве плюс пять, без осадков."), "normal weather answer must not be interim");
    require(!is_interim_status("В зимней сессии осталось два экзамена"), "normal answer must not be interim");
    require(!is_interim_status("Сейчас в Москве плюс пять") && !is_interim_status("") &&
                !is_interim_status("..."), "stubs must match the whole nonempty phrase");
    require(is_interim_status(" «ОДНУ — СЕКУНДУ…» ") && is_interim_status("СЕЙЧАС СВЕРЮ, ВСЁ ЛИ ГОТОВО"),
            "Cyrillic uppercase and Unicode punctuation must normalize");
    for (const auto stub : {"секунду", "секундочку", "минуту", "минутку", "одну секунду",
                            "одну минуту", "подожди", "подождите", "сейчас", "момент",
                            "проверяю", "смотрю", "ищу"}) {
        require(is_interim_status(stub), "each specified hold-on stub must be interim");
    }
    for (const auto promise : {"сейчас проверю", "сейчас перепроверю", "сейчас сверю", "сейчас посмотрю",
                               "сейчас уточню", "сейчас найду", "сейчас гляну", "вернусь с ответом",
                               "пришлю результат", "уже проверяю", "уже смотрю"}) {
        require(is_interim_status(promise), "each continuation-promise stem must be interim");
    }
}

void marks_interim_segments_before_cleaning() {
    ResponseAssembler assembler("C_TARGET", "B_DOT");
    const auto interim = assembler.on_event(message("1", "Готовлю ответ [WaIt]"));
    require(interim && interim->is_interim && interim->text == "Готовлю ответ" && !interim->is_delta,
            "raw wait marker must set interim flag before speech cleaning strips it");
    const auto heuristic = assembler.on_event(message("2", "Секунду."));
    require(heuristic && heuristic->is_interim, "Russian heuristic must set segment interim flag");
    const auto final = assembler.on_event(message("3", "В Москве плюс пять, без осадков."));
    require(final && !final->is_interim, "normal reply must not be marked interim");

    auto edit = message("edit", "Проверяю источники [WAIT]");
    edit.subtype = "message_changed";
    edit.inner_ts = "4";
    const auto untracked = assembler.on_event(edit);
    require(untracked && untracked->is_interim && !untracked->is_delta && untracked->text == "Проверяю источники",
            "untracked edits must retain raw interim status and strip wait marker");
    edit.text = "Проверяю источники. Сейчас уточню [wait]";
    const auto delta = assembler.on_event(edit);
    require(delta && delta->is_interim && delta->is_delta && delta->text == ". Сейчас уточню",
            "appended interim delta must retain its flag without speaking the wait marker");
    edit.inner_ts = "3";
    edit.text = "В Москве плюс пять, без осадков. Ветер слабый.";
    const auto final_delta = assembler.on_event(edit);
    require(final_delta && final_delta->is_delta && !final_delta->is_interim && final_delta->text == "Ветер слабый.",
            "normal appended answer must not be marked interim");
}

void enforces_channel_and_dot_bot_id_allowlist() {
    ResponseAssembler assembler("C_TARGET", "B_DOT");
    auto event = message();
    event.event_id = "E_ALLOWLIST";
    event.channel = "C_OTHER";
    require(!assembler.on_event(event), "wrong channel must be rejected");
    event.channel = "C_TARGET";
    event.bot_id.clear();
    event.user = "U_PLACEHOLDER";
    require(!assembler.on_event(event), "human messages must be rejected");
    event.bot_id = "B_SELF";
    require(!assembler.on_event(event), "own bot must be rejected to prevent echoes");
    event.bot_id = "B_DOT";
    require(assembler.on_event(event).has_value(), "only allowlisted bot/channel must emit; rejected events must not poison dedup");
    ResponseAssembler no_channel("", "B_DOT");
    event.channel.clear();
    require(!no_channel.on_event(event), "empty configured channel must fail closed");
    ResponseAssembler no_bot("C_TARGET", "");
    event.channel = "C_TARGET";
    event.bot_id.clear();
    require(!no_bot.on_event(event), "empty configured bot must fail closed");
}

void emits_complete_messages_immediately_and_tracks_multi_message_thread() {
    ResponseAssembler assembler("C_TARGET", "B_DOT");
    auto event = message("1700000002.000100", "**Первый** ответ");
    event.thread_ts = "1700000001.000100";
    const auto first = assembler.on_event(event);
    require(first && first->text == "Первый ответ" && !first->is_delta &&
                first->channel == "C_TARGET" && first->message_ts == event.ts && first->thread_ts == event.thread_ts,
            "first complete message must emit immediately with cleaned text and thread metadata");
    event.ts = "1700000003.000100";
    event.text = "Второй ответ";
    const auto second = assembler.on_event(event);
    require(second && second->text == event.text && !second->is_delta &&
                second->message_ts == event.ts && second->thread_ts == "1700000001.000100",
            "second message in the same thread must emit immediately");
}

void emits_only_appended_delta_on_message_changed() {
    ResponseAssembler assembler("C_TARGET", "B_DOT");
    auto event = message("1700000010.000100", "Проверка озвучки: это исходный текст.");
    event.thread_ts = "1700000001.000100";
    const auto initial = assembler.on_event(event);
    require(initial && initial->text == event.text && !initial->is_delta, "initial text must emit in full");
    event.subtype = "message_changed";
    event.ts = "1700000014.000200";
    event.inner_ts = "1700000010.000100";
    event.text = "Проверка озвучки: это исходный текст.  Дополнение: если колонка произнесла «зелёный чай», она озвучила правку.";
    const auto delta = assembler.on_event(event);
    require(delta && delta->text == "Дополнение: если колонка произнесла «зелёный чай», она озвучила правку." &&
                delta->message_ts == "1700000010.000100" && delta->thread_ts == event.thread_ts && delta->is_delta,
            "edit must emit only the trimmed appended suffix using the original message timestamp");
    require(!assembler.on_event(event), "identical edit must not emit twice");
    event.text = "Исправленный текст.";
    require(!assembler.on_event(event), "in-place rewrite must not be re-spoken");
    event.text += " Новый хвост.";
    const auto after_rewrite = assembler.on_event(event);
    require(after_rewrite && after_rewrite->text == "Новый хвост." && after_rewrite->is_delta,
            "rewrite must update the baseline for subsequent appended text");
}

void deduplicates_event_id_and_bounds_memory() {
    ResponseAssembler assembler("C_TARGET", "B_DOT", 2);
    auto first = message("1", "Первый");
    first.event_id = "E1";
    require(assembler.on_event(first).has_value(), "first event must emit");
    auto duplicate = message("2", "Дубликат");
    duplicate.event_id = "E1";
    require(!assembler.on_event(duplicate), "duplicate event ID must be rejected even with a different timestamp");
    for (int i = 2; i <= 4; ++i) {
        auto event = message(std::to_string(i));
        event.event_id = "E" + std::to_string(i);
        require(assembler.on_event(event).has_value(), "inserting beyond message capacity must emit");
    }
    require(!assembler.on_event(first), "oldest event ID must remain tracked up to twice the message capacity");
    auto fifth = message("5");
    fifth.event_id = "E5";
    require(assembler.on_event(fifth).has_value(), "inserting beyond event capacity must emit");
    require(!assembler.on_event(fifth), "recent event ID must remain deduplicated");
    require(assembler.on_event(first).has_value(), "oldest message and event ID must both be evicted FIFO");

    ResponseAssembler fifo("C_TARGET", "B_DOT", 2);
    require(fifo.on_event(message("1", "A")).has_value(), "FIFO fixture must emit");
    require(fifo.on_event(message("2", "B")).has_value(), "FIFO fixture must emit");
    auto edit = message("edit", "A appended");
    edit.subtype = "message_changed";
    edit.inner_ts = "1";
    require(fifo.on_event(edit).has_value(), "tracked edit must emit");
    require(fifo.on_event(message("3", "C")).has_value(), "FIFO overflow must emit");
    const auto evicted = fifo.on_event(edit);
    require(evicted && !evicted->is_delta && evicted->text == edit.text,
            "edits must not refresh FIFO position; an evicted edit must emit as untracked");
    require(!fifo.on_event(message("3", "changed")), "recent timestamp must remain deduplicated without event ID");

    ResponseAssembler zero("C_TARGET", "B_DOT", 0);
    require(zero.on_event(first).has_value() && zero.on_event(first).has_value(),
            "zero capacity must emit without retaining message or event state");
}

void handles_missing_fields_empty_text_and_unsupported_subtypes() {
    ResponseAssembler assembler("C_TARGET", "B_DOT");
    require(!assembler.on_event(message("")), "normal message needs a timestamp");
    require(!assembler.on_event(message("1", "<https://example.test>")), "empty cleaned text must not emit");
    require(assembler.on_event(message("1")).has_value(), "empty text must not reserve the timestamp");
    require(!assembler.on_event(message("1", "different")), "duplicate timestamp must not emit");
    for (const auto subtype : {"message_deleted", "channel_join"}) {
        auto event = message("2");
        event.subtype = subtype;
        require(!assembler.on_event(event), "unsupported subtype must not emit");
    }
    auto edit = message("", "Initial edit");
    edit.subtype = "message_changed";
    require(!assembler.on_event(edit), "edit needs an inner or outer timestamp");
    edit.ts = "2";
    const auto untracked = assembler.on_event(edit);
    require(untracked && untracked->message_ts == "2" && untracked->text == "Initial edit" && !untracked->is_delta,
            "untracked edit must emit full cleaned text using outer timestamp as fallback");
    edit.text = " ** ";
    require(!assembler.on_event(edit), "empty cleaned edit must not emit or replace tracked text");
    edit.text = "Initial edit plus";
    const auto delta = assembler.on_event(edit);
    require(delta && delta->is_delta && delta->text == "plus", "fallback timestamp and prior baseline must remain usable");
    edit.text = "Initial";
    require(!assembler.on_event(edit), "shortening a message must not re-speak it");
    edit.text = "Initially";
    const auto adjacent = assembler.on_event(edit);
    require(adjacent && adjacent->text == "ly" && adjacent->is_delta, "append need not start at a word boundary");
}

void parses_hello_disconnect_and_malformed_json() {
    const auto hello = parse_socket_envelope(R"({"type":"hello","num_connections":1})");
    require(hello && hello->kind == EnvelopeKind::Hello && !hello->message, "hello must parse without a message");
    const auto disconnect = parse_socket_envelope(R"({"type":"disconnect","reason":"refresh_requested"})");
    require(disconnect && disconnect->kind == EnvelopeKind::Disconnect &&
                disconnect->disconnect_reason == "refresh_requested", "disconnect must preserve its reason");
    for (const auto malformed : {"{not json", "[]", "null", "42", "\"text\""}) {
        require(!parse_socket_envelope(malformed), "malformed or non-object envelopes must be rejected without throwing");
    }
    const auto unknown = parse_socket_envelope(R"({"type":"future","envelope_id":"env-42"})");
    require(unknown && unknown->kind == EnvelopeKind::Unknown && unknown->envelope_id == "env-42",
            "unknown envelope must preserve its ACK ID");
    const auto wrong_types = parse_socket_envelope(R"({"type":[],"envelope_id":12})");
    require(wrong_types && wrong_types->kind == EnvelopeKind::Unknown && wrong_types->envelope_id.empty(),
            "wrong field types must not throw");
    for (const auto payload : {R"({"type":"events_api"})", R"({"type":"events_api","payload":[]})",
                               R"({"type":"events_api","payload":{"event":null}})",
                               R"({"type":"events_api","payload":{"event":{"type":"reaction_added"}}})"}) {
        const auto envelope = parse_socket_envelope(payload);
        require(envelope && envelope->kind == EnvelopeKind::EventsApi && !envelope->message,
                "missing or unsupported events must leave an ACKable envelope");
    }
}

void parses_events_api_normal_and_message_changed_and_feeds_assembler() {
    const auto normal = parse_socket_envelope(R"({"envelope_id":"env-1","type":"events_api","payload":{"event_id":"Ev001","event":{"type":"message","channel":"C_TARGET","user":"U_DOT","bot_id":"B_DOT","ts":"1700000010.000100","thread_ts":"1700000001.000000","text":"Проверка озвучки: это исходный текст."}}})");
    const auto changed = parse_socket_envelope(R"({"envelope_id":"env-2","type":"events_api","payload":{"event_id":"Ev002","event":{"type":"message","subtype":"message_changed","channel":"C_TARGET","ts":"1700000014.000200","message":{"type":"message","user":"U_DOT","bot_id":"B_DOT","ts":"1700000010.000100","thread_ts":"1700000001.000000","text":"Проверка озвучки: это исходный текст.  Дополнение: зелёный чай."}}}})");
    require(normal && normal->kind == EnvelopeKind::EventsApi && normal->envelope_id == "env-1" && normal->message &&
                normal->message->event_id == "Ev001" && normal->message->subtype.empty() &&
                normal->message->user == "U_DOT", "normal golden envelope must populate message metadata");
    require(changed && changed->kind == EnvelopeKind::EventsApi && changed->envelope_id == "env-2" && changed->message &&
                changed->message->event_id == "Ev002" && changed->message->subtype == "message_changed" &&
                changed->message->ts == "1700000014.000200" && changed->message->user == "U_DOT",
            "changed golden envelope must populate outer and nested metadata");
    ResponseAssembler assembler("C_TARGET", "B_DOT");
    const auto first = assembler.on_event(*normal->message);
    require(first && first->text == "Проверка озвучки: это исходный текст." && !first->is_delta &&
                first->thread_ts == "1700000001.000000", "normal envelope must emit full text immediately");
    const auto delta = assembler.on_event(*changed->message);
    require(delta && delta->text == "Дополнение: зелёный чай." && delta->is_delta &&
                delta->message_ts == "1700000010.000100" && delta->thread_ts == first->thread_ts,
            "nested original timestamp must identify the baseline and emit only the appended delta");

    auto fixture = nlohmann::json::parse(R"({"type":"events_api","payload":{"event":{"type":"message","bot_id":"B_DOT","user":"U_DOT","thread_ts":"outer","text":"","message":{"bot_id":"nested","user":"nested","thread_ts":"inner","text":"nested"}}}})");
    const auto outer = parse_socket_envelope(fixture.dump());
    require(outer && outer->message && outer->message->bot_id == "B_DOT" && outer->message->user == "U_DOT" &&
                outer->message->thread_ts == "outer" && outer->message->text.empty(),
            "nonempty outer identity fields and even empty outer text must take precedence");
    auto& event = fixture["payload"]["event"];
    event["bot_id"] = "";
    event["user"] = nullptr;
    event["thread_ts"] = 42;
    event["text"] = false;
    const auto fallback = parse_socket_envelope(fixture.dump());
    require(fallback && fallback->message && fallback->message->bot_id == "nested" && fallback->message->user == "nested" &&
                fallback->message->thread_ts == "inner" && fallback->message->text == "nested",
            "empty or non-string outer fields must fall back to nested fields");
    const auto missing = parse_socket_envelope(R"({"type":"events_api","payload":{"event_id":null,"event":{"type":"message","subtype":null,"channel":[],"bot_id":null,"user":1,"ts":null,"thread_ts":false,"text":{},"message":[]}}})");
    require(missing && missing->message && missing->message->event_id.empty() && missing->message->channel.empty() &&
                missing->message->subtype.empty() && missing->message->bot_id.empty() && missing->message->user.empty() &&
                missing->message->ts.empty() && missing->message->inner_ts.empty() &&
                missing->message->thread_ts.empty() && missing->message->text.empty(),
            "missing, null and wrong-type direct fields must become empty strings");
}

void builds_ack_and_post_message_and_parses_web_api_responses() {
    using Json = nlohmann::json;
    require(Json::parse(build_ack_payload("env-42")) == Json{{"envelope_id", "env-42"}}, "ACK must round-trip its envelope ID");
    const std::string escaped = "env-\"\\\n\t";
    require(Json::parse(build_ack_payload(escaped))["envelope_id"] == escaped, "ACK must escape special characters");
    const std::string text = "Текст: \"чай\"\\\nстрока";
    const auto body = Json::parse(build_post_message_body("C_TARGET", text));
    require(body == Json{{"channel", "C_TARGET"}, {"text", text}} && !body.contains("thread_ts"),
            "post body must preserve text and omit empty thread timestamp");
    const auto threaded = Json::parse(build_post_message_body("C_TARGET", text, "1700000001.000000"));
    require(threaded == Json{{"channel", "C_TARGET"}, {"text", text}, {"thread_ts", "1700000001.000000"}},
            "post body must include a nonempty thread timestamp");
    const auto connection = parse_connections_open_response(R"({"ok":true,"url":"wss://example.test/socket"})");
    require(connection.ok && connection.wss_url == "wss://example.test/socket" && connection.error.empty(),
            "connections.open must accept a TLS websocket URL");
    const auto insecure = parse_connections_open_response(R"({"ok":true,"url":"ws://example.test/socket"})");
    require(!insecure.ok && !insecure.error.empty(), "connections.open must reject non-TLS websocket URLs");
    const auto denied = parse_connections_open_response(R"({"ok":false,"error":"invalid_auth"})");
    require(!denied.ok && denied.error == "invalid_auth", "API error must be preserved");
    const auto post = parse_post_message_response(R"({"ok":true,"ts":"1700000010.000100"})");
    require(post.ok && post.ts == "1700000010.000100" && post.error.empty(), "successful post must extract timestamp");
    const auto auth = parse_auth_test_response(R"({"ok":true,"bot_id":"B_DOT","user_id":"U_DOT"})");
    require(auth.ok && auth.bot_id == "B_DOT" && auth.user_id == "U_DOT" && auth.error.empty(),
            "successful auth must extract bot and user IDs");
    const auto optional_auth = parse_auth_test_response(R"({"ok":true,"bot_id":null,"user_id":1})");
    require(optional_auth.ok && optional_auth.bot_id.empty() && optional_auth.user_id.empty(), "auth IDs are optional strings");
    require(parse_auth_test_response(R"({"ok":true})").ok, "auth success does not require IDs");
    for (const auto invalid : {"{not json", "[]", "null", "42", R"({"ok":"true"})", R"({"ok":1})", "{}",
                               R"({"ok":false,"error":"invalid_auth"})"}) {
        const auto open_error = parse_connections_open_response(invalid);
        const auto post_error = parse_post_message_response(invalid);
        const auto auth_error = parse_auth_test_response(invalid);
        require(!open_error.ok && !open_error.error.empty() && !post_error.ok && !post_error.error.empty() &&
                    !auth_error.ok && !auth_error.error.empty(), "malformed and failed API responses must return errors without throwing");
    }
    for (const auto invalid : {R"({"ok":true})", R"({"ok":true,"url":"","ts":""})",
                               R"({"ok":true,"url":42,"ts":false})", R"({"ok":true,"url":null,"ts":null})"}) {
        require(!parse_connections_open_response(invalid).ok && !parse_post_message_response(invalid).ok,
                "successful responses still require nonempty string URL or timestamp");
    }
}

void parses_conversations_history_chronologically() {
    const std::string response = R"({"ok":true,"has_more":false,"messages":[
        {"type":"message","ts":"1700000002.100000","text":"Готов результат","bot_id":"B_DOT","user":"U_DOT","thread_ts":"1700000000.000001"},
        {"type":"message","ts":"1700000001.099999","text":"Первый ответ","bot_id":"B_DOT","subtype":null},
        {"type":"message","ts":"1700000000.000001","text":"Запрос","user":"U_PERSON","subtype":"bot_message"}
    ]})";
    const auto result = parse_history_response(response, "C_TARGET");
    require(result.ok && result.error.empty() && result.messages.size() == 3, "history must parse all messages");
    require(result.messages[0].ts == "1700000000.000001" && result.messages[1].ts == "1700000001.099999" &&
                result.messages[2].ts == "1700000002.100000", "history must reverse Slack order into chronological order");
    const auto& newest = result.messages[2];
    require(newest.channel == "C_TARGET" && newest.bot_id == "B_DOT" && newest.user == "U_DOT" &&
                newest.thread_ts == "1700000000.000001" && newest.text == "Готов результат" &&
                newest.subtype.empty() && newest.event_id.empty() && newest.inner_ts.empty(),
            "history must extract message fields and use the requested channel");
    require(result.messages[0].bot_id.empty() && result.messages[0].user == "U_PERSON" &&
                result.messages[0].subtype == "bot_message" && result.messages[0].thread_ts.empty() &&
                result.messages[1].subtype.empty(), "optional identity, thread, and null subtype fields must be supported");
    const auto exclusive = parse_history_response(response, "C_TARGET", "1700000000.000001");
    require(exclusive.ok && exclusive.messages.size() == 2 && exclusive.messages.front().ts == "1700000001.099999",
            "history must defensively exclude the oldest boundary timestamp");
    const auto denied = parse_history_response(R"({"ok":false,"error":"missing_scope"})", "C_TARGET");
    require(!denied.ok && denied.messages.empty() && denied.error == "missing_scope", "history API errors must propagate");
    for (const auto invalid : {"{bad", "[]", "null", R"({"ok":"true"})", R"({"ok":true})", R"({"ok":true,"messages":{}})"}) {
        const auto failed = parse_history_response(invalid, "C_TARGET");
        require(!failed.ok && !failed.error.empty() && failed.messages.empty(), "malformed history must fail cleanly");
    }
    require(parse_history_response(R"({"ok":true,"messages":[]})", "C_TARGET").ok, "empty history must succeed");
    const auto body = nlohmann::json::parse(build_history_body("C_TARGET", "1700000000.000001"));
    require(body == nlohmann::json{{"channel", "C_TARGET"}, {"oldest", "1700000000.000001"},
                                  {"inclusive", false}, {"limit", 20}}, "history body must use an exclusive cursor and default limit");
    require(nlohmann::json::parse(build_history_body("C_TARGET", "", 7))["limit"] == 7,
            "history body must preserve the requested limit");
}

void computes_capped_exponential_backoff_with_jitter() {
    require(compute_backoff_ms(0, 0) == 1000, "initial backoff must be one second");
    require(compute_backoff_ms(3, 0) == 8000, "backoff must grow exponentially");
    require(compute_backoff_ms(20, 0) == 60000, "backoff must cap before jitter");
    require(compute_backoff_ms(1, 25) == 2500, "positive jitter must scale capped backoff");
    require(compute_backoff_ms(1, -25) == 1500, "negative jitter must scale capped backoff");
    require(compute_backoff_ms(-1, 0) == 1000 && compute_backoff_ms(1, 100) == 2500 &&
                compute_backoff_ms(1, -100) == 1500, "attempt and jitter must clamp to allowed ranges");
    require(compute_backoff_ms(20, 25) == 75000 && compute_backoff_ms(20, -25) == 45000,
            "jitter must apply after the maximum cap");
    require(compute_backoff_ms(30, 0, 1, 1000000) == 65536, "exponent must cap at sixteen");
    require(compute_backoff_ms(0, -25, 1, 10) == 100, "backoff must never be shorter than 100 ms");
    require(compute_backoff_ms(std::numeric_limits<int>::max(), 25, std::numeric_limits<int>::max(),
                               std::numeric_limits<int>::max()) == std::numeric_limits<int>::max(),
            "large inputs must not overflow the backoff result");
}

struct FakeSessionState {
    std::vector<WsRecvResult> incoming;
    std::vector<std::string> texts;
    std::vector<std::string> pings;
    std::vector<std::string> pongs;
    std::size_t received = 0;
    int closes = 0;
    std::function<void()> on_exhausted;
    std::function<void(std::size_t)> on_receive;
};

class FakeWebSocketSession : public IWebSocketSession {
public:
    explicit FakeWebSocketSession(std::shared_ptr<FakeSessionState> state) : state_(std::move(state)) {}
    bool send_text(std::string_view payload) override { state_->texts.emplace_back(payload); return true; }
    bool send_ping(std::string_view payload) override { state_->pings.emplace_back(payload); return true; }
    bool send_pong(std::string_view payload) override { state_->pongs.emplace_back(payload); return true; }
    WsRecvResult recv_frame() override {
        if (state_->on_receive) state_->on_receive(state_->received);
        if (state_->received < state_->incoming.size()) return state_->incoming[state_->received++];
        if (state_->on_exhausted) state_->on_exhausted();
        return {};
    }
    void close() override { ++state_->closes; }

private:
    std::shared_ptr<FakeSessionState> state_;
};

struct RecordedPost {
    std::string url;
    std::string token;
    std::string body;
};

class FakeSlackTransport : public ISlackTransport {
public:
    std::vector<RecordedPost> posts;
    std::vector<std::string> connections;
    std::function<HttpResponse()> on_post;
    std::function<std::unique_ptr<IWebSocketSession>()> on_connect;

    HttpResponse post_json(std::string_view url, const dot_station::core::Secret& token,
                           std::string_view body) override {
        posts.push_back({std::string(url), std::string(token.value()), std::string(body)});
        return on_post ? on_post() : HttpResponse{200, R"({"ok":true,"url":"wss://example.test/socket"})", {}};
    }
    std::unique_ptr<IWebSocketSession> connect_websocket(std::string_view url) override {
        connections.emplace_back(url);
        require(connections.size() < 10, "unexpected reconnect loop");
        return on_connect ? on_connect() : nullptr;
    }
};

dot_station::core::Config slack_config() {
    dot_station::core::Config config;
    config.channel_id = "C_TARGET";
    config.dot_bot_id = "B_DOT";
    config.slack_app_token = dot_station::core::Secret("xapp-fake-app");
    config.slack_bot_token = dot_station::core::Secret("xoxb-fake-bot");
    return config;
}

WsRecvResult text_frame(std::string text) {
    return {WsRecvStatus::Frame, {WsFrameOpcode::Text, std::move(text)}};
}

const std::string normal_envelope = R"({"envelope_id":"env-1","type":"events_api","payload":{"event_id":"Ev001","event":{"type":"message","channel":"C_TARGET","bot_id":"B_DOT","ts":"1700000010.000100","thread_ts":"1700000001.000000","text":"Проверка озвучки: это исходный текст."}}})";
const std::string changed_envelope = R"({"envelope_id":"env-2","type":"events_api","payload":{"event_id":"Ev002","event":{"type":"message","subtype":"message_changed","channel":"C_TARGET","ts":"1700000014.000200","message":{"bot_id":"B_DOT","ts":"1700000010.000100","thread_ts":"1700000001.000000","text":"Проверка озвучки: это исходный текст.  Дополнение: зелёный чай."}}}})";

void acks_envelopes_responds_to_ping_and_dispatches_segments() {
    std::ostringstream logs;
    dot_station::core::Logger logger(logs);
    std::atomic<bool> stop{false};
    FakeSlackTransport transport;
    const auto first = std::make_shared<FakeSessionState>();
    first->incoming = {
        text_frame(R"({"type":"hello"})"),
        {WsRecvStatus::Frame, {WsFrameOpcode::Ping, "hb"}},
        text_frame(normal_envelope), text_frame(changed_envelope),
        {WsRecvStatus::Timeout, {}},
        text_frame(R"({"type":"disconnect","reason":"refresh_requested"})")
    };
    const auto second = std::make_shared<FakeSessionState>();
    transport.on_connect = [&]() -> std::unique_ptr<IWebSocketSession> {
        if (transport.connections.size() == 2) stop.store(true);
        return std::make_unique<FakeWebSocketSession>(transport.connections.size() == 1 ? first : second);
    };
    std::vector<int> sleeps;
    SlackClient client(slack_config(), logger, transport, [&](int ms) { sleeps.push_back(ms); });
    std::vector<SpokenSegment> segments;
    client.run_socket_loop([&](const SpokenSegment& segment) {
        require(first->texts.size() == segments.size() + 1, "ACK must be sent before dispatching a segment");
        segments.push_back(segment);
    }, stop);
    require(transport.posts.size() == 2 && transport.connections.size() == 2, "Disconnect must reconnect immediately");
    for (const auto& post : transport.posts) {
        require(post.url == "https://slack.com/api/apps.connections.open" && post.token == "xapp-fake-app" && post.body == "{}",
                "connections.open must use the app token and empty JSON object");
    }
    for (const auto& url : transport.connections) require(url == "wss://example.test/socket", "must connect to returned URL");
    require(first->received == first->incoming.size(), "Timeout must preserve the connection through Disconnect");
    require(first->pongs == std::vector<std::string>{"hb"}, "Ping payload must be echoed in a Pong");
    require(first->texts.size() == 2 && nlohmann::json::parse(first->texts[0]) == nlohmann::json{{"envelope_id", "env-1"}} &&
                nlohmann::json::parse(first->texts[1]) == nlohmann::json{{"envelope_id", "env-2"}}, "both envelopes must be ACKed");
    require(segments.size() == 2 && !segments[0].is_delta && segments[0].text == "Проверка озвучки: это исходный текст." &&
                segments[1].is_delta && segments[1].text == "Дополнение: зелёный чай." &&
                segments[0].thread_ts == "1700000001.000000" && segments[1].thread_ts == segments[0].thread_ts,
            "callbacks must receive the full message then appended delta with thread metadata");
    require(sleeps.empty(), "idle timeout and clean Disconnect must not back off");
    require(first->closes == 1 && second->closes == 1, "sessions must close on reconnect and shutdown");
}

void reconnects_when_half_open_socket_stops_answering_ping() {
    std::ostringstream logs;
    dot_station::core::Logger logger(logs);
    std::atomic<bool> stop{false};
    std::int64_t now_ms = 0;
    FakeSlackTransport transport;
    const auto first = std::make_shared<FakeSessionState>();
    first->incoming = {
        text_frame(R"({"type":"hello"})"),
        {WsRecvStatus::Timeout, {}}, {WsRecvStatus::Timeout, {}},
        {WsRecvStatus::Timeout, {}}, {WsRecvStatus::Timeout, {}},
        {WsRecvStatus::Timeout, {}}
    };
    const std::vector<std::int64_t> receive_times{0, 24999, 25000, 30000, 39999, 40000};
    first->on_receive = [&](std::size_t index) {
        require(index < receive_times.size(), "half-open session must reconnect at the Pong deadline");
        if (index == 2) require(first->pings.empty(), "must not Ping before the silence interval");
        if (index >= 3) require(first->pings == std::vector<std::string>{"keepalive"},
                                "must send exactly one Ping while awaiting a response");
        now_ms = receive_times[index];
    };
    const auto second = std::make_shared<FakeSessionState>();
    second->incoming = {text_frame(R"({"type":"hello"})"), text_frame(normal_envelope)};
    second->on_exhausted = [&] { stop.store(true); };
    transport.on_connect = [&]() -> std::unique_ptr<IWebSocketSession> {
        require(transport.connections.size() <= 2, "heartbeat recovery must need only one reconnect");
        if (transport.connections.size() == 2) {
            require(first->closes == 1 && now_ms == 40000,
                    "half-open session must close at the Pong deadline before reconnecting");
        }
        return std::make_unique<FakeWebSocketSession>(transport.connections.size() == 1 ? first : second);
    };
    std::vector<int> sleeps;
    SlackClient client(slack_config(), logger, transport, [&](int ms) { sleeps.push_back(ms); },
                       25000, 15000, [&] { return now_ms; });
    std::vector<SpokenSegment> segments;
    client.run_socket_loop([&](const SpokenSegment& segment) {
        segments.push_back(segment);
        stop.store(true);
    }, stop);
    require(first->received == first->incoming.size() && first->pings == std::vector<std::string>{"keepalive"},
            "heartbeat must wait the full Pong timeout without sending duplicate Pings");
    require(transport.connections.size() == 2 && first->closes == 1 && second->closes == 1,
            "heartbeat timeout must close the old session and open a new one");
    require(segments.size() == 1 && segments[0].text == "Проверка озвучки: это исходный текст." &&
                second->texts == std::vector<std::string>{build_ack_payload("env-1")},
            "reconnected session must ACK and dispatch the Dot reply");
    require(sleeps == std::vector<int>{1000}, "heartbeat timeout must use reconnect backoff");
    require(logs.str().find("Socket Mode heartbeat timed out; reconnecting") != std::string::npos,
            "heartbeat timeout must be logged");
}

void pong_resets_pending_heartbeat_and_keeps_session_alive() {
    std::ostringstream logs;
    dot_station::core::Logger logger(logs);
    std::atomic<bool> stop{false};
    std::int64_t now_ms = 0;
    FakeSlackTransport transport;
    const auto session = std::make_shared<FakeSessionState>();
    session->incoming = {
        text_frame(R"({"type":"hello"})"),
        {WsRecvStatus::Timeout, {}},
        {WsRecvStatus::Frame, {WsFrameOpcode::Pong, "keepalive"}},
        {WsRecvStatus::Timeout, {}}, {WsRecvStatus::Timeout, {}}, {WsRecvStatus::Timeout, {}},
        {WsRecvStatus::Frame, {WsFrameOpcode::Pong, "keepalive"}},
        {WsRecvStatus::Timeout, {}}, text_frame(normal_envelope)
    };
    const std::vector<std::int64_t> receive_times{0, 25000, 30000, 40000, 54999, 55000, 60000, 70000, 70001};
    session->on_receive = [&](std::size_t index) {
        require(index < receive_times.size(), "session must deliver the reply after successful heartbeats");
        if (index >= 2 && index <= 5) {
            require(session->pings.size() == 1, "Pong must restart the full silence interval");
        }
        if (index >= 6) require(session->pings.size() == 2, "next Ping must follow the refreshed silence interval");
        now_ms = receive_times[index];
    };
    transport.on_connect = [&]() -> std::unique_ptr<IWebSocketSession> {
        require(transport.connections.size() == 1, "Pong responses must prevent reconnecting");
        return std::make_unique<FakeWebSocketSession>(session);
    };
    std::vector<int> sleeps;
    SlackClient client(slack_config(), logger, transport, [&](int ms) { sleeps.push_back(ms); },
                       25000, 15000, [&] { return now_ms; });
    std::vector<SpokenSegment> segments;
    client.run_socket_loop([&](const SpokenSegment& segment) {
        segments.push_back(segment);
        stop.store(true);
    }, stop);
    require(transport.connections.size() == 1 && session->closes == 1 && sleeps.empty(),
            "Pong must keep the session alive until normal shutdown without backoff");
    require(session->pings == std::vector<std::string>{"keepalive", "keepalive"} &&
                session->received == session->incoming.size() && segments.size() == 1,
            "successful heartbeats must allow continued Dot replies on the same session");
}

void posts_message_with_and_without_thread_ts() {
    std::ostringstream logs;
    dot_station::core::Logger logger(logs);
    FakeSlackTransport transport;
    transport.on_post = [] { return HttpResponse{200, R"({"ok":true,"ts":"1700000010.000100"})", {}}; };
    SlackClient client(slack_config(), logger, transport);
    const std::string text = "Текст: \"чай\"\\\nстрока";
    const auto plain = client.post_message(text);
    const auto threaded = client.post_message(text, "1700000001.000000");
    require(plain.ok && threaded.ok && plain.ts == "1700000010.000100" && threaded.ts == plain.ts,
            "successful posts must parse returned ts");
    require(transport.posts.size() == 2, "both messages must be posted");
    for (const auto& post : transport.posts) {
        require(post.url == "https://slack.com/api/chat.postMessage" && post.token == "xoxb-fake-bot",
                "chat.postMessage must target Web API with bot token, never app token");
    }
    using Json = nlohmann::json;
    require(Json::parse(transport.posts[0].body) == Json{{"channel", "C_TARGET"}, {"text", text}}, "plain body must omit thread_ts");
    require(Json::parse(transport.posts[1].body) == Json{{"channel", "C_TARGET"}, {"text", text}, {"thread_ts", "1700000001.000000"}},
            "threaded body must include thread_ts");
    transport.on_post = [] { return HttpResponse{200, R"({"ok":false,"error":"invalid_auth"})", {}}; };
    const auto rejected = client.post_message("test");
    require(!rejected.ok && rejected.error == "invalid_auth", "Slack post errors must propagate");
    transport.on_post = [] { return HttpResponse{503, R"({"ok":true,"ts":"unexpected"})", {}}; };
    require(!client.post_message("test").ok, "HTTP errors must not be treated as Slack success");
}

void fetches_history_with_bot_token_and_handles_errors() {
    std::ostringstream logs;
    dot_station::core::Logger logger(logs);
    FakeSlackTransport transport;
    transport.on_post = [] { return HttpResponse{200, R"({"ok":true,"messages":[
        {"ts":"1700000002.000000","text":"second","bot_id":"B_DOT"},
        {"ts":"1700000001.000000","text":"first","bot_id":"B_DOT"},
        {"ts":"1700000000.000000","text":"boundary","bot_id":"B_DOT"}
    ]})", {}}; };
    SlackClient client(slack_config(), logger, transport);
    const auto result = client.fetch_history("1700000000.000000", 7);
    require(result.ok && result.messages.size() == 2 && result.messages.front().text == "first" &&
                result.messages.back().text == "second", "client history must be chronological and exclude the cursor");
    require(transport.posts.size() == 1 && transport.posts[0].url == "https://slack.com/api/conversations.history" &&
                transport.posts[0].token == "xoxb-fake-bot", "history must target Web API with the bot token");
    require(nlohmann::json::parse(transport.posts[0].body) == nlohmann::json{
                {"channel", "C_TARGET"}, {"oldest", "1700000000.000000"}, {"inclusive", false}, {"limit", 7}},
            "history request must pass channel, cursor, and limit");
    require(client.fetch_history("").ok && nlohmann::json::parse(transport.posts.back().body)["limit"] == 20,
            "client must support an empty cursor and default limit");
    transport.on_post = [] { return HttpResponse{200, R"({"ok":false,"error":"missing_scope"})", {}}; };
    require(client.fetch_history("").error == "missing_scope", "Slack history errors must propagate");
    transport.on_post = [] { return HttpResponse{503, R"({"ok":true,"messages":[]})", {}}; };
    const auto unavailable = client.fetch_history("");
    require(!unavailable.ok && unavailable.error == "HTTP status 503", "HTTP failures must not parse as Slack success");
    transport.on_post = [] { return HttpResponse{0, {}, "transport failed"}; };
    require(client.fetch_history("").error == "transport failed", "history transport failures must propagate");
    require(logs.str().find("xoxb-fake-bot") == std::string::npos && logs.str().find("xapp-fake-app") == std::string::npos,
            "history client logs must never contain tokens");
}

void backs_off_on_connection_open_failure() {
    std::ostringstream logs;
    dot_station::core::Logger logger(logs);
    std::atomic<bool> stop{false};
    FakeSlackTransport transport;
    transport.on_post = [] { return HttpResponse{200, R"({"ok":false,"error":"invalid_auth"})", {}}; };
    std::vector<int> sleeps;
    SlackClient client(slack_config(), logger, transport, [&](int ms) { sleeps.push_back(ms); stop.store(true); });
    client.run_socket_loop([](const SpokenSegment&) { require(false, "failed connection must not dispatch"); }, stop);
    require(sleeps == std::vector<int>{1000}, "first connections.open failure must back off 1000 ms");
    require(transport.posts.size() == 1 && transport.connections.empty(), "failed open must never connect a WebSocket");
}

void authenticates_with_bot_token_and_handles_http_errors() {
    std::ostringstream logs;
    dot_station::core::Logger logger(logs);
    FakeSlackTransport transport;
    transport.on_post = [] { return HttpResponse{200, R"({"ok":true,"bot_id":"B_SELF","user_id":"U_SELF"})", {}}; };
    SlackClient client(slack_config(), logger, transport);
    const auto auth = client.auth_test();
    require(auth.ok && auth.bot_id == "B_SELF" && auth.user_id == "U_SELF", "auth.test must parse bot and user IDs");
    require(transport.posts.size() == 1 && transport.posts[0].url == "https://slack.com/api/auth.test" &&
                transport.posts[0].token == "xoxb-fake-bot" && transport.posts[0].body == "{}", "auth.test must use bot token");
    transport.on_post = [] { return HttpResponse{0, {}, "transport failed"}; };
    const auto failed = client.auth_test();
    require(!failed.ok && failed.error == "transport failed", "transport failure must propagate from auth.test");
}

void retains_deduplication_across_reconnects() {
    std::ostringstream logs;
    dot_station::core::Logger logger(logs);
    std::atomic<bool> stop{false};
    FakeSlackTransport transport;
    const auto first = std::make_shared<FakeSessionState>();
    const auto second = std::make_shared<FakeSessionState>();
    first->incoming = {text_frame(normal_envelope), {WsRecvStatus::Frame, {WsFrameOpcode::Close, {}}}};
    second->incoming = {text_frame(normal_envelope), text_frame(changed_envelope), {WsRecvStatus::Timeout, {}}};
    second->on_exhausted = [&] { stop.store(true); };
    transport.on_connect = [&]() -> std::unique_ptr<IWebSocketSession> {
        return std::make_unique<FakeWebSocketSession>(transport.connections.size() == 1 ? first : second);
    };
    std::vector<int> sleeps;
    SlackClient client(slack_config(), logger, transport, [&](int ms) { sleeps.push_back(ms); });
    std::vector<SpokenSegment> segments;
    client.run_socket_loop([&](const SpokenSegment& segment) { segments.push_back(segment); }, stop);
    require(segments.size() == 2 && !segments[0].is_delta && segments[1].is_delta && segments[1].text == "Дополнение: зелёный чай.",
            "replayed event must be deduplicated and prior text retained for edits after reconnect");
    require(second->texts.size() == 2, "replayed envelopes still require ACKs");
    require(sleeps == std::vector<int>{1000}, "Close must back off but stopping after Timeout must not");
}

void fails_closed_on_missing_ca_bundle() {
    std::ostringstream logs;
    dot_station::core::Logger logger(logs);
    MbedTlsTransport transport("/nonexistent/ca-bundle.pem", logger);
    const dot_station::core::Secret token("xoxb-fake-bot");
    // Check the exact fail-closed result before any external hostname could be contacted.
    const auto local = transport.post_json("https://127.0.0.1:1/api/auth.test", token, "{}");
    require(!local.ok() && local.status_code == 0 && local.body.empty() && local.error == "Failed to load CA bundle",
            "missing CA must fail closed before attempting a connection");
    const auto response = transport.post_json("https://slack.com/api/auth.test", token, "{}");
    require(!response.ok() && response.error == "Failed to load CA bundle", "missing CA must reject HTTPS");
    require(!transport.connect_websocket("wss://wss-primary.slack.com/link"), "missing CA must reject WSS");
    require(transport.post_json("http://slack.com/api/auth.test", token, "{}").error == "HTTPS URL required",
            "non-TLS HTTP URLs must be rejected before CA loading");
    require(!transport.connect_websocket("ws://wss-primary.slack.com/link"), "non-TLS WebSocket URLs must be rejected");
    MbedTlsTransport empty("", logger);
    require(empty.post_json("https://slack.com/api/auth.test", token, "{}").error == "Failed to load CA bundle" &&
                !empty.connect_websocket("wss://wss-primary.slack.com/link"), "empty CA path must also fail closed");
    require(logs.str().find(token.value()) == std::string::npos, "transport logs must never include bearer tokens");
}

} // namespace

int main() {
    struct Test { const char* name; void (*run)(); };
    const Test tests[] = {
        {"TextCleaner.ExtractsSlackLinkLabelsAndDropsBareUrls", extracts_slack_link_labels_and_drops_bare_urls},
        {"TextCleaner.StripsMarkdownAndDecodesEntities", strips_markdown_and_decodes_entities},
        {"TextCleaner.StripsWaitMarkerAndDetectsInterimStatuses", strips_wait_marker_and_detects_interim_statuses},
        {"ResponseAssembler.MarksInterimSegmentsBeforeCleaning", marks_interim_segments_before_cleaning},
        {"ResponseAssembler.EnforcesChannelAndDotBotIdAllowlist", enforces_channel_and_dot_bot_id_allowlist},
        {"ResponseAssembler.EmitsCompleteMessagesImmediatelyAndTracksMultiMessageThread", emits_complete_messages_immediately_and_tracks_multi_message_thread},
        {"ResponseAssembler.EmitsOnlyAppendedDeltaOnMessageChanged", emits_only_appended_delta_on_message_changed},
        {"ResponseAssembler.DeduplicatesEventIdAndBoundsMemory", deduplicates_event_id_and_bounds_memory},
        {"ResponseAssembler.HandlesMissingFieldsEmptyTextAndUnsupportedSubtypes", handles_missing_fields_empty_text_and_unsupported_subtypes},
        {"SlackProtocol.ParsesHelloDisconnectAndMalformedJson", parses_hello_disconnect_and_malformed_json},
        {"SlackProtocol.ParsesEventsApiNormalAndMessageChangedAndFeedsAssembler", parses_events_api_normal_and_message_changed_and_feeds_assembler},
        {"SlackProtocol.BuildsAckAndPostMessageAndParsesWebApiResponses", builds_ack_and_post_message_and_parses_web_api_responses},
        {"SlackProtocol.ParsesConversationsHistoryChronologically", parses_conversations_history_chronologically},
        {"SlackProtocol.ComputesCappedExponentialBackoffWithJitter", computes_capped_exponential_backoff_with_jitter},
        {"SlackClient.AcksEnvelopesRespondsToPingAndDispatchesSegments", acks_envelopes_responds_to_ping_and_dispatches_segments},
        {"SlackClient.ReconnectsWhenHalfOpenSocketStopsAnsweringPing", reconnects_when_half_open_socket_stops_answering_ping},
        {"SlackClient.PongResetsPendingHeartbeatAndKeepsSessionAlive", pong_resets_pending_heartbeat_and_keeps_session_alive},
        {"SlackClient.PostsMessageWithAndWithoutThreadTs", posts_message_with_and_without_thread_ts},
        {"SlackClient.FetchesHistoryWithBotTokenAndHandlesErrors", fetches_history_with_bot_token_and_handles_errors},
        {"SlackClient.BacksOffOnConnectionOpenFailure", backs_off_on_connection_open_failure},
        {"SlackClient.AuthenticatesWithBotTokenAndHandlesHttpErrors", authenticates_with_bot_token_and_handles_http_errors},
        {"SlackClient.RetainsDeduplicationAcrossReconnects", retains_deduplication_across_reconnects},
        {"MbedTlsTransport.FailsClosedOnMissingCaBundle", fails_closed_on_missing_ca_bundle},
    };
    int failed = 0;
    for (const auto& test : tests) {
        try {
            test.run();
            std::cout << "[PASS] " << test.name << '\n';
        } catch (const std::exception& error) {
            ++failed;
            std::cerr << "[FAIL] " << test.name << ": " << error.what() << '\n';
        }
    }
    std::cout << std::size(tests) << " tests, " << failed << " failed\n";
    return failed == 0 ? 0 : 1;
}

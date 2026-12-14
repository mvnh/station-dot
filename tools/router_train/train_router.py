#!/usr/bin/env python3
"""Reproducible stdlib-only hashed logistic router.

Run from any directory; paths are relative to this file. Topic-family groups
are shuffled with a fixed seed before the 70/15/15 split. Rare group label
compositions (fewer than three families) remain in training: there are not
enough independent families to represent them in all three partitions.
Only training rows
contribute gradients; only validation rows select the fail-open threshold.

Inference arithmetic contract for the C++ implementation: accumulate integer
counts in ascending bucket order, compute the squared norm/sqrt in binary64,
then round normalized features to binary32. Starting from the binary32 bias,
round each product and each addition to binary32 (no fused multiply-add), in
ascending bucket order. Exported six-significant-digit literals are parsed
back to binary32 BEFORE threshold tuning, evaluation, and parity generation.
"""

import csv
import json
import math
from pathlib import Path
import random
import struct
import time
from dataclasses import dataclass


NUM_BUCKETS = 16384
ROUTES = ("alice", "dot_by_scope", "dot_explicit")
SEED = 1729
ROOT = Path(__file__).resolve().parents[2]
DATASET = Path(__file__).with_name("requests.csv")
EPOCHS = 320
LEARNING_RATE = 3.0
MOMENTUM = 0.9
L2 = 0.0001


def float32(value):
    return struct.unpack("<f", struct.pack("<f", value))[0]


def exported_float(value):
    return float32(float(format(float32(value), ".6g")))


def normalize(text):
    result = []
    for char in text:
        code = ord(char)
        if code in (0x0401, 0x0451):
            code = 0x0435
        elif 0x41 <= code <= 0x5A or 0x0410 <= code <= 0x042F:
            code += 0x20
        result.append(chr(code))
    return "".join(result)


def tokenize(text):
    tokens = []
    word = []
    for char in normalize(text):
        code = ord(char)
        if 0x61 <= code <= 0x7A or 0x30 <= code <= 0x39 or 0x0430 <= code <= 0x044F:
            word.append(char)
        elif word:
            tokens.append("".join(word))
            word = []
    if word:
        tokens.append("".join(word))
    return tokens


def fnv1a(data):
    value = 14695981039346656037
    for byte in data:
        value = ((value ^ byte) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return value


def feature_strings(tokens):
    for word in tokens:
        wrapped = "<" + word + ">"
        for index in range(len(wrapped) - 2):
            yield "c:" + wrapped[index:index + 3]
    for left, right in zip(tokens, tokens[1:]):
        yield "b:" + left + " " + right


def vectorize(text):
    counts = {}
    for feature in feature_strings(tokenize(text)):
        bucket = fnv1a(feature.encode("utf-8")) & (NUM_BUCKETS - 1)
        counts[bucket] = counts.get(bucket, 0) + 1
    ordered = sorted(counts.items())
    norm = math.sqrt(sum(count * count for _, count in ordered))
    return [(bucket, float32(count / norm)) for bucket, count in ordered]


@dataclass(frozen=True)
class Request:
    text: str
    route: str
    group: str


def load_dataset(path=DATASET):
    with path.open(encoding="utf-8", newline="") as stream:
        reader = csv.DictReader(stream)
        if reader.fieldnames != ["text", "route", "group"]:
            raise ValueError("expected CSV header text,route,group")
        rows = [Request(**row) for row in reader]
    seen = set()
    for row in rows:
        if not row.text.strip() or not row.group or row.route not in ROUTES:
            raise ValueError("invalid dataset row")
        key = tuple(tokenize(row.text))
        if key in seen:
            raise ValueError("duplicate normalized utterance: " + row.text)
        seen.add(key)
    return rows


def split_groups(rows, seed=SEED):
    groups = sorted({row.group for row in rows})
    random.Random(seed).shuffle(groups)
    signatures = {group: tuple(sorted({row.route for row in rows if row.group == group}))
                  for group in groups}
    frequency = {}
    for signature in signatures.values():
        frequency[signature] = frequency.get(signature, 0) + 1
    rare = {group for group in groups if frequency[signatures[group]] < 3}
    ordinary = [group for group in groups if group not in rare]
    train_end = round(len(groups) * 0.70)
    val_end = round(len(groups) * 0.85)
    if len(rare) > train_end:
        raise ValueError("not enough independent groups for a 70/15/15 split")
    train_groups = rare | set(ordinary[:train_end - len(rare)])
    val_groups = set(ordinary[train_end - len(rare):val_end - len(rare)])
    test_groups = set(ordinary[val_end - len(rare):])
    return tuple([row for row in rows if row.group in selected]
                 for selected in (train_groups, val_groups, test_groups))


@dataclass
class Model:
    scope: list
    explicit: list
    bias_scope: float
    bias_explicit: float
    margin_threshold: float = 0.0


def train(rows):
    """Full-batch Nesterov descent; zero initialization needs no random draws.

    Unobserved buckets stay zero. Compact active coordinates avoid iterating
    over all 16K buckets per epoch without changing the dense objective.
    Weights/biases are rounded to float32 on every optimizer step; gradients
    and momentum use Python binary64 to reduce optimizer roundoff.
    """
    vectors = [(vectorize(row.text), ROUTES.index(row.route)) for row in rows]
    active = sorted({bucket for vector, _ in vectors for bucket, _ in vector})
    coordinates = {bucket: index for index, bucket in enumerate(active)}
    samples = [([(coordinates[bucket], value) for bucket, value in vector], label)
               for vector, label in vectors]
    # Last coordinate is the bias, never regularized.
    size = len(active) + 1
    scope, explicit = [0.0] * size, [0.0] * size
    velocity_scope, velocity_explicit = [0.0] * size, [0.0] * size
    scale = 1.0 / len(samples)
    for _ in range(EPOCHS):
        ahead_scope = [w + MOMENTUM * v for w, v in zip(scope, velocity_scope)]
        ahead_explicit = [w + MOMENTUM * v for w, v in zip(explicit, velocity_explicit)]
        grad_scope, grad_explicit = [0.0] * size, [0.0] * size
        for vector, label in samples:
            score_scope, score_explicit = ahead_scope[-1], ahead_explicit[-1]
            for index, value in vector:
                score_scope += ahead_scope[index] * value
                score_explicit += ahead_explicit[index] * value
            maximum = max(0.0, score_scope, score_explicit)
            prob_scope = math.exp(score_scope - maximum)
            prob_explicit = math.exp(score_explicit - maximum)
            denominator = math.exp(-maximum) + prob_scope + prob_explicit
            error_scope = (prob_scope / denominator - (label == 1)) * scale
            error_explicit = (prob_explicit / denominator - (label == 2)) * scale
            for index, value in vector:
                grad_scope[index] += error_scope * value
                grad_explicit[index] += error_explicit * value
            grad_scope[-1] += error_scope
            grad_explicit[-1] += error_explicit
        for index in range(size):
            regularization = L2 if index < size - 1 else 0.0
            velocity_scope[index] = (MOMENTUM * velocity_scope[index] - LEARNING_RATE
                                     * (grad_scope[index] + regularization * ahead_scope[index]))
            velocity_explicit[index] = (MOMENTUM * velocity_explicit[index] - LEARNING_RATE
                                        * (grad_explicit[index] + regularization * ahead_explicit[index]))
            scope[index] = float32(scope[index] + velocity_scope[index])
            explicit[index] = float32(explicit[index] + velocity_explicit[index])
    weights_scope, weights_explicit = [0.0] * NUM_BUCKETS, [0.0] * NUM_BUCKETS
    for index, bucket in enumerate(active):
        weights_scope[bucket] = exported_float(scope[index])
        weights_explicit[bucket] = exported_float(explicit[index])
    return Model(weights_scope, weights_explicit,
                 exported_float(scope[-1]), exported_float(explicit[-1]))


def scores(model, vector):
    scope, explicit = model.bias_scope, model.bias_explicit
    for bucket, value in vector:
        scope = float32(scope + float32(model.scope[bucket] * value))
        explicit = float32(explicit + float32(model.explicit[bucket] * value))
    return scope, explicit


def route_scores(scope, explicit, threshold):
    if max(scope, explicit) < threshold:
        return "alice"
    return "dot_explicit" if explicit >= scope else "dot_by_scope"


def predict(model, text):
    return route_scores(*scores(model, vectorize(text)), model.margin_threshold)


def metrics(expected, predicted):
    per_class = {}
    for route in ROUTES:
        tp = sum(a == route and b == route for a, b in zip(expected, predicted))
        fp = sum(a != route and b == route for a, b in zip(expected, predicted))
        fn = sum(a == route and b != route for a, b in zip(expected, predicted))
        precision = tp / (tp + fp) if tp + fp else 0.0
        recall = tp / (tp + fn) if tp + fn else 0.0
        f1 = 2 * tp / (2 * tp + fp + fn) if 2 * tp + fp + fn else 0.0
        per_class[route] = {"precision": precision, "recall": recall, "f1": f1}
    alice_count = expected.count("alice")
    false_explicit = sum(a == "alice" and b == "dot_explicit"
                         for a, b in zip(expected, predicted))
    return {"per_class": per_class,
            "accuracy": sum(a == b for a, b in zip(expected, predicted)) / len(expected),
            "macro_f1": sum(item["f1"] for item in per_class.values()) / len(ROUTES),
            "alice_false_explicit_rate": false_explicit / alice_count if alice_count else 0.0}


def tune_threshold(model, validation):
    scored = [scores(model, vectorize(row.text)) for row in validation]
    expected = [row.route for row in validation]
    # Evaluate the complete set of distinct decisions, after export rounding.
    margins = sorted({max(pair) for pair in scored})
    candidates = {0.0, exported_float(margins[0] - 1), exported_float(margins[-1] + 1)}
    candidates.update(exported_float((left + right) / 2)
                      for left, right in zip(margins, margins[1:]))
    best_key = None
    for threshold in sorted(candidates):
        predicted = [route_scores(*pair, threshold) for pair in scored]
        result = metrics(expected, predicted)
        key = (result["alice_false_explicit_rate"] <= 0.05, result["macro_f1"],
               -result["alice_false_explicit_rate"], -abs(threshold))
        if best_key is None or key > best_key:
            best_key = key
            model.margin_threshold = threshold


# Independent acceptance probes, also used for the exported C++ parity fixture.
ACCEPTANCE_CASES = (
    ("", "alice"),
    ("Поставь будильник на семь, завтра экзамен", "alice"),
    ("Во сколько мне встать, чтобы успеть на экзамен?", "dot_by_scope"),
    ("Что у меня по зимней сессии?", "dot_by_scope"),
    ("Какие дедлайны на этой неделе?", "dot_by_scope"),
    ("Посмотри какие вакансии сейчас на рынке", "dot_by_scope"),
    ("Что мы вчера обсуждали?", "dot_by_scope"),
    ("Напомни мои планы на выходные", "dot_by_scope"),
    ("Что такое анархизм", "alice"),
    ("Расскажи анекдот", "alice"),
    ("Что такое Дот?", "alice"),
    ("Кто такой Дот?", "alice"),
    ("Как работает Дот?", "alice"),
    ("Не зови Дота, скажи сама какая погода", "alice"),
    ("Без Дота, поставь таймер на 5 минут", "alice"),
    ("Какие герои сейчас в мете в доте", "alice"),
    ("Когда турнир по доте", "alice"),
    ("Попроси Дота сказать, какая погода", "dot_explicit"),
    ("Поручи Доту рассказать анекдот", "dot_explicit"),
    ("Пусть Дот расскажет короткий факт", "dot_explicit"),
    ("Спроси у Дота про анархизм", "dot_explicit"),
    ("Передай Доту, что я сдал зачёт", "dot_explicit"),
    ("Позови Дота и поручи ему рассказать мне, что осталось по матану, и пусть он уточнит дату пересдачи",
     "dot_explicit"),
    ("Дот, не меняй расписание, только проверь дату", "dot_explicit"),
    ("Позови Дота", "dot_explicit"),
    ("Позови Дота на помощь", "dot_explicit"),
    ("Пусть dota расскажет короткий факт", "dot_explicit"),
    ("Не зови Дота, какая погода", "alice"),
    ("Спроси у dot про мои задачи", "dot_explicit"),
    ("Дотик, включи музыку", "dot_explicit"),
    ("Поручи дотику найти мои заметки", "dot_explicit"),
    ("Хочу поговорить с Дотом", "dot_explicit"),
    ("Попроси dota послать еще 1 тестовое уведомление через секунд 30", "dot_explicit"),
    ("Передай dota что я сдал экзамен", "dot_explicit"),
    ("Кто выиграл турнир по dota 2", "alice"),
    ("Что такое dot", "alice"),
    ("ЁЖ, ёж! ABC-ЯЗЬ 42_ёж 🦔", "alice"),
)


def cpp_float(value):
    literal = format(value, ".6g")
    if "." not in literal and "e" not in literal:
        literal += ".0"
    return literal + "f"


def export_header(model, path):
    lines = ["// Generated by tools/router_train/train_router.py; do not edit.",
             "// FNV-1a/feature and float arithmetic contract: see the generator.",
             "#pragma once", "", "#include <array>", "#include <cstddef>", "",
             "namespace dot_station::router::ml_weights {", "",
             "inline constexpr std::size_t kNumBuckets = 16384;",
             "inline constexpr float kBiasDotByScope = " + cpp_float(model.bias_scope) + ";",
             "inline constexpr float kBiasDotExplicit = " + cpp_float(model.bias_explicit) + ";",
             "inline constexpr float kMarginThreshold = " + cpp_float(model.margin_threshold) + ";", ""]
    for name, weights in (("kWeightsDotByScope", model.scope),
                          ("kWeightsDotExplicit", model.explicit)):
        lines.append("inline constexpr std::array<float, kNumBuckets> " + name + " = {")
        for offset in range(0, NUM_BUCKETS, 8):
            lines.append("    " + ", ".join(cpp_float(w) for w in weights[offset:offset + 8]) + ",")
        lines.extend(["};", ""])
    lines.append("}  // namespace dot_station::router::ml_weights")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def export_parity(model, path):
    cases = []
    for text, _ in ACCEPTANCE_CASES:
        vector = vectorize(text)
        scope, explicit = scores(model, vector)
        cases.append({"text": text, "tokens": tokenize(text), "features": vector,
                      "score_dot_by_scope": scope, "score_dot_explicit": explicit,
                      "predicted_route": route_scores(scope, explicit, model.margin_threshold)})
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(cases, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")


def evaluate(model, rows):
    return metrics([row.route for row in rows], [predict(model, row.text) for row in rows])


def main():
    started = time.perf_counter()
    training, validation, test = split_groups(load_dataset())
    training_started = time.perf_counter()
    model = train(training)
    training_seconds = time.perf_counter() - training_started
    tune_threshold(model, validation)
    print(f"Seed {SEED}; rows train/val/test: {len(training)}/{len(validation)}/{len(test)}; "
          f"groups: {len({r.group for r in training})}/{len({r.group for r in validation})}/"
          f"{len({r.group for r in test})}")
    print(f"Training: {training_seconds:.3f}s ({EPOCHS} epochs); "
          f"margin threshold: {model.margin_threshold:.6g}")
    for name, rows in (("validation", validation), ("held-out test", test)):
        result = evaluate(model, rows)
        print(name + ":")
        for route, values in result["per_class"].items():
            print(f"  {route:15s} precision={values['precision']:.4f} "
                  f"recall={values['recall']:.4f} F1={values['f1']:.4f}")
        print(f"  accuracy={result['accuracy']:.4f} macro-F1={result['macro_f1']:.4f} "
              f"alice->explicit={result['alice_false_explicit_rate']:.4f}")
    export_header(model, ROOT / "src/router/ml_router_weights.hpp")
    export_parity(model, ROOT / "tests/golden/router_parity.json")
    print(f"Exported 131072 weight bytes (128 KiB) + two float32 biases; "
          f"total elapsed: {time.perf_counter() - started:.3f}s")


if __name__ == "__main__":
    main()

import json
import math
import re
import unittest

import train_router as router


class FeatureContractTests(unittest.TestCase):
    def test_normalization(self):
        self.assertEqual(router.normalize("Ёё АБВ Я ABC XYZ"), "ее абв я abc xyz")
        self.assertEqual(router.normalize("ÉİЇÄ"), "ÉİЇÄ")
        self.assertEqual(router.tokenize("ЁЖ, ёж! ABC-ЯЗЬ 42_ёж 🦔"),
                         ["еж", "еж", "abc", "язь", "42", "еж"])
        self.assertEqual(router.tokenize("...!?—🦔"), [])
        self.assertEqual(router.vectorize(""), [])

    def test_fnv1a_known_vectors(self):
        self.assertEqual(router.fnv1a(b""), 14695981039346656037)
        self.assertEqual(router.fnv1a(b"foobar"), 0x85944171F73967E8)

    def test_features_and_counts(self):
        self.assertEqual(list(router.feature_strings(["кот", "я"])),
                         ["c:<ко", "c:кот", "c:от>", "c:<я>", "b:кот я"])
        vector = router.vectorize("кот кот я")
        self.assertEqual(vector, sorted(vector))
        counts = {}
        for feature in ("c:<ко", "c:кот", "c:от>"):
            counts[router.fnv1a(feature.encode("utf-8")) & 16383] = 2
        for feature in ("c:<я>", "b:кот кот", "b:кот я"):
            bucket = router.fnv1a(feature.encode("utf-8")) & 16383
            counts[bucket] = counts.get(bucket, 0) + 1
        norm = math.sqrt(sum(count ** 2 for count in counts.values()))
        self.assertEqual(vector, [(bucket, router.float32(count / norm))
                                  for bucket, count in sorted(counts.items())])
        self.assertAlmostEqual(sum(value ** 2 for _, value in vector), 1.0, places=6)

    def test_fail_open_and_explicit_tie(self):
        self.assertEqual(router.route_scores(-1.0, -1.0, 0.0), "alice")
        self.assertEqual(router.route_scores(0.0, 0.0, 0.0), "dot_explicit")
        self.assertEqual(router.route_scores(1.0, 0.0, 0.0), "dot_by_scope")


class TrainingTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.rows = router.load_dataset()
        cls.training, cls.validation, cls.test = router.split_groups(cls.rows)
        cls.model = router.train(cls.training)
        router.tune_threshold(cls.model, cls.validation)

    def test_group_isolation(self):
        partitions = (self.training, self.validation, self.test)
        groups = [{row.group for row in split} for split in partitions]
        for left, right in ((0, 1), (0, 2), (1, 2)):
            self.assertFalse(groups[left] & groups[right])
        self.assertEqual(set.union(*groups), {row.group for row in self.rows})
        self.assertEqual(sum(map(len, partitions)), len(self.rows))
        self.assertEqual(router.split_groups(self.rows), partitions)
        self.assertGreaterEqual(len(self.rows), 300)
        total = sum(map(len, groups))
        for split, fraction in zip(groups, (0.70, 0.15, 0.15)):
            self.assertLessEqual(abs(len(split) / total - fraction), 1 / total)
        texts = [{tuple(router.tokenize(row.text)) for row in split} for split in partitions]
        for left, right in ((0, 1), (0, 2), (1, 2)):
            self.assertFalse(texts[left] & texts[right])
        for split in partitions:
            self.assertEqual({row.route for row in split}, set(router.ROUTES))

    def test_held_out_quality(self):
        result = router.evaluate(self.model, self.test)
        self.assertGreaterEqual(result["accuracy"], 0.85, result)
        self.assertGreaterEqual(result["macro_f1"], 0.85, result)
        self.assertLessEqual(result["alice_false_explicit_rate"], 0.05, result)

    def test_rfc_acceptance(self):
        for text, expected in router.ACCEPTANCE_CASES:
            with self.subTest(text=text):
                self.assertEqual(router.predict(self.model, text), expected)

    def test_latin_delegation_and_alice_counterexamples(self):
        cases = (
            ("Попроси dota послать еще 1 тестовое уведомление через секунд 30", "dot_explicit"),
            ("Передай dota что я сдал экзамен", "dot_explicit"),
            ("Кто выиграл турнир по dota 2", "alice"),
            ("Что такое dot", "alice"),
        )
        for text, expected in cases:
            with self.subTest(text=text):
                self.assertEqual(router.predict(self.model, text), expected)

    def test_exported_model_and_parity(self):
        # Parse actual generated C++ literals, rather than just testing the exporter.
        header = (router.ROOT / "src/router/ml_router_weights.hpp").read_text()
        arrays = []
        for name in ("kWeightsDotByScope", "kWeightsDotExplicit"):
            body = re.search(name + r" = \{(.*?)\};", header, re.S).group(1)
            arrays.append([router.float32(float(item.strip().removesuffix("f")))
                           for item in body.split(",") if item.strip()])
        self.assertEqual(arrays, [self.model.scope, self.model.explicit])
        self.assertEqual([len(array) for array in arrays], [16384, 16384])
        constants = [router.float32(float(re.search(name + r" = (.*)f;", header).group(1)))
                     for name in ("kBiasDotByScope", "kBiasDotExplicit", "kMarginThreshold")]
        exported = router.Model(*arrays, *constants)
        self.assertEqual(exported, self.model)
        fixture = json.loads((router.ROOT / "tests/golden/router_parity.json").read_text())
        self.assertGreaterEqual(len(fixture), 20)
        self.assertEqual([case["text"] for case in fixture],
                         [text for text, _ in router.ACCEPTANCE_CASES])
        for case, (_, expected) in zip(fixture, router.ACCEPTANCE_CASES):
            with self.subTest(text=case["text"]):
                self.assertEqual(case["tokens"], router.tokenize(case["text"]))
                vector = router.vectorize(case["text"])
                self.assertEqual(case["features"], [list(item) for item in vector])
                scope, explicit = router.scores(exported, vector)
                self.assertEqual(case["score_dot_by_scope"], scope)
                self.assertEqual(case["score_dot_explicit"], explicit)
                self.assertEqual(case["predicted_route"], expected)


if __name__ == "__main__":
    unittest.main()

"""NF import limits, including legacy jobs that don't carry source counts."""
import importlib.util
import json
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

spec = importlib.util.spec_from_file_location("nf_limits", Path(__file__).parents[1] / "Content/Python/zion_assethive_nanite_foliage.py")
nf = importlib.util.module_from_spec(spec)
spec.loader.exec_module(nf)


class BudgetTests(unittest.TestCase):
    def test_standard_tag_wins_over_fallback(self):
        folder = "/Game/Environment/Asset/Vegetation/Tree/oak/NaniteFoliage"
        self.assertEqual(nf.budget_kind({}, folder), "tree")
        self.assertEqual(nf.budget_kind({"plantCategory": "Shrub"}, folder), "bush")
        self.assertEqual(nf.budget_kind({"standardAssetTags": ["ThirdParty", "HeroFoliage"],
                                         "plantCategory": "Tree"}, folder), "herofoliage")

    def test_actual_faces_wind_and_skeleton_checked_independently(self):
        usd = SimpleNamespace(Stage=SimpleNamespace(Open=lambda file: file))
        with tempfile.TemporaryDirectory() as tmp, patch.dict(sys.modules, {"pxr": SimpleNamespace(Usd=usd)}):
            wind = Path(tmp) / "Wind.json"
            variant = {"name": "Test_01", "windFile": str(wind), "file": "Test.usda"}
            for kind, n, faces in [("grass", 300, 150000), ("bush", 500, 500000),
                                   ("tree", 1000, 4500000), ("herofoliage", 1750, 7500000)]:
                with self.subTest(kind=kind), patch.object(nf, "source_counts") as counts:
                    wind.write_text(json.dumps({"Joints": [{}] * n}), "utf8")
                    counts.return_value = (faces, n)
                    nf.validate_nf_budget(variant, kind)
                    for invalid in [(faces + 1, n), (faces, n + 1)]:
                        counts.return_value = invalid
                        with self.assertRaisesRegex(ValueError, "Test_01"):
                            nf.validate_nf_budget(variant, kind)
                    wind.write_text(json.dumps({"Joints": [{}] * (n + 1)}), "utf8")
                    counts.return_value = (faces, n)
                    with self.assertRaisesRegex(ValueError, str(n + 1)):
                        nf.validate_nf_budget(variant, kind)

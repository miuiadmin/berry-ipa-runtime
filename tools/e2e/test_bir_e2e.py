import json
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import bir_e2e as e2e


class LocatorTest(unittest.TestCase):
    def test_parse_bounds(self):
        self.assertEqual(e2e.parse_bounds("[10,20][110,260]"), (10, 20, 100, 240))
        self.assertEqual(e2e.parse_bounds("bad"), (0, 0, 0, 0))

    def test_guest_tree_flatten_and_find(self):
        tree = {
            "ok": True, "key_window": True, "node_count": 3,
            "nodes": [
                {"id": 1, "parent": 0, "depth": 0, "class": "UIWindow",
                 "text": "", "x": 0, "y": 0, "w": 1080, "h": 2400, "visible": True},
                {"id": 2, "parent": 1, "depth": 1, "class": "UILabel",
                 "text": "Hello Berry", "x": 100, "y": 200, "w": 300, "h": 40, "visible": True},
                {"id": 3, "parent": 1, "depth": 1, "class": "UIButton",
                 "text": "Continue", "x": 300, "y": 900, "w": 480, "h": 120,
                 "visible": True, "clickable": True, "has_actions": True},
            ],
        }
        nodes = e2e.flatten_guest_tree(tree)
        self.assertEqual(len(nodes), 3)
        hits = e2e.find_nodes(nodes, text="Continue")
        self.assertEqual(len(hits), 1)
        self.assertTrue(hits[0].clickable)
        self.assertEqual((hits[0].cx, hits[0].cy), (540, 960))
        hits = e2e.find_nodes(nodes, text_contains="berry", case_sensitive=False)
        self.assertEqual(len(hits), 1)
        self.assertEqual(hits[0].text, "Hello Berry")

    def test_shell_xml_parse(self):
        xml = """<?xml version='1.0' encoding='UTF-8' standalone='yes' ?>
        <hierarchy rotation="0">
          <node index="0" text="导入 IPA" resource-id="com.berry.ipa.runtime:id/import"
                class="android.widget.Button" package="com.berry.ipa.runtime"
                content-desc="import" clickable="true" enabled="true" bounds="[40,120][400,260]" />
        </hierarchy>"""
        nodes = e2e.parse_uiautomator_xml(xml)
        self.assertEqual(len(nodes), 1)
        n = nodes[0]
        self.assertEqual(n.text, "导入 IPA")
        self.assertEqual(n.resource_id, "com.berry.ipa.runtime:id/import")
        self.assertTrue(n.clickable)
        self.assertEqual((n.x, n.y, n.w, n.h), (40, 120, 360, 140))
        self.assertEqual(e2e.find_nodes(nodes, resource_id="com.berry.ipa.runtime:id/import")[0].id, 1)


if __name__ == "__main__":
    unittest.main()

import json
from pathlib import Path
import tempfile
import unittest
from product import sha256, verify_product

class ProductTests(unittest.TestCase):
    def desktop_fixture(self, root, names):
        for name in names:
            (root / name).write_bytes(b'MSJPDT1\0model' if name == 'dict_japanese.dat' else name.encode())
        manifest = {'manifest_version': 1, 'format_version': 1, 'profile': 'desktop',
                    'engine_compatibility': {'dictionary_format': 1},
                    'files': {name: {'sha256': sha256(root / name), 'size': (root / name).stat().st_size}
                              for name in names}}
        (root / 'dictionary-manifest.json').write_text(json.dumps(manifest))
        return manifest

    def test_desktop_product_is_the_three_databases(self):
        databases = ('msime.db', 'english.db', 'others.db')
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            # A product without any Japanese data is complete, and says nothing about a model format.
            self.desktop_fixture(root, databases)
            verify_product(root, 'desktop')
            verify_product(root, 'desktop', databases)
            # Asking for a file the manifest does not list is an error, not a silent pass.
            with self.assertRaises(ValueError): verify_product(root, 'desktop', ['dict_japanese.dat'])
            (root / 'others.db').write_bytes(b'changed')
            with self.assertRaises(ValueError): verify_product(root, 'desktop')
            # A database missing from the manifest, or an unknown extra file, is a different product.
            self.desktop_fixture(root, databases[:2])
            with self.assertRaises(ValueError): verify_product(root, 'desktop')
            self.desktop_fixture(root, databases + ('extra.db',))
            with self.assertRaises(ValueError): verify_product(root, 'desktop')

    def test_published_manifests_may_still_list_the_japanese_model(self):
        published = ('msime.db', 'english.db', 'others.db', 'dict_japanese.dat', 'mozc_dictionary_oss_README.txt')
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            manifest = self.desktop_fixture(root, published)
            manifest['engine_compatibility']['japanese_model_magic'] = 'MSJPDT1'
            (root / 'dictionary-manifest.json').write_text(json.dumps(manifest))
            # The release lists five files; a consumer that only fetched the databases still verifies.
            (root / 'dict_japanese.dat').unlink()
            (root / 'mozc_dictionary_oss_README.txt').unlink()
            verify_product(root, 'desktop')
            verify_product(root, 'desktop', published[:3])
            # The model is only checked when a caller asks for it by name.
            with self.assertRaises(ValueError): verify_product(root, 'desktop', published)
            (root / 'mozc_dictionary_oss_README.txt').write_bytes(b'mozc_dictionary_oss_README.txt')
            (root / 'dict_japanese.dat').write_bytes(b'MSJPDT1\0model')
            verify_product(root, 'desktop', published)
            manifest['engine_compatibility']['japanese_model_magic'] = 'OTHER'
            (root / 'dictionary-manifest.json').write_text(json.dumps(manifest))
            with self.assertRaises(ValueError): verify_product(root, 'desktop', published)
            verify_product(root, 'desktop')

    def test_mobile_integrity_and_compatibility_rejections(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / 'msime.db').write_bytes(b'fixture')
            (root / 'msime.db.sha256').write_bytes(b'checksum')
            manifest = {'manifest_version': 1, 'format_version': 1, 'profile': 'mobile',
                        'engine_compatibility': {'dictionary_format': 1},
                        'files': {name: {'sha256': sha256(root / name), 'size': (root / name).stat().st_size}
                                  for name in ('msime.db', 'msime.db.sha256')}}
            def write():
                (root / 'dictionary-manifest.json').write_text(json.dumps(manifest))
            write()
            verify_product(root, 'mobile')
            with self.assertRaises(ValueError): verify_product(root, 'desktop')
            manifest['engine_compatibility']['dictionary_format'] = 2
            write()
            with self.assertRaises(ValueError): verify_product(root, 'mobile')
            manifest['engine_compatibility']['dictionary_format'] = 1
            write()
            (root / 'msime.db').write_bytes(b'changed')
            with self.assertRaises(ValueError): verify_product(root, 'mobile')
            with self.assertRaises(ValueError): verify_product(root, 'mobile', ['../msime.db'])

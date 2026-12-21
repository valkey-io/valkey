import contextlib
import importlib.util
import io
import tempfile
import unittest
from pathlib import Path


spec = importlib.util.spec_from_file_location(
    "req_res_log_validator", Path(__file__).with_name("req-res-log-validator.py")
)
validator = importlib.util.module_from_spec(spec)
spec.loader.exec_module(validator)

GET = b"3\r\nGET\r\n5\r\nord:k\r\n12\r\n__argv_end__\r\n"
PUSH = b">2\r\n+invalidate\r\n*1\r\n$5\r\nord:k\r\n"
VALUE = b"$3\r\nnew\r\n"
ATTRIBUTES = b"|1\r\n+source\r\n+cache\r\n"
DOCS = {"get": {"reply_schema": {"type": "string"}}}


class TestReqResLogValidator(unittest.TestCase):
    def process(self, content):
        with tempfile.TemporaryDirectory() as directory:
            log = Path(directory) / "test.reqres"
            log.write_bytes(content)
            with contextlib.redirect_stdout(io.StringIO()):
                return validator.process_file(DOCS, log)

    def test_pushes_before_reply(self):
        self.assertEqual(
            self.process(GET + PUSH + ATTRIBUTES + PUSH + VALUE + GET + VALUE),
            {"get": 2},
        )

    def test_pushes_after_reply(self):
        self.assertEqual(
            self.process(GET + VALUE + PUSH + GET + VALUE + ATTRIBUTES + PUSH),
            {"get": 2},
        )

    def test_push_does_not_hide_invalid_reply(self):
        with self.assertRaisesRegex(RuntimeError, "42 is not of type"):
            self.process(GET + PUSH + b":42\r\n")

    def test_array_with_push_contents_is_still_a_reply(self):
        with self.assertRaisesRegex(RuntimeError, "JSON schema validation error"):
            self.process(GET + PUSH.replace(b">", b"*", 1))

    def test_push_without_reply_is_an_error(self):
        with self.assertRaisesRegex(EOFError, "expected a RESP reply"):
            self.process(GET + PUSH)


if __name__ == "__main__":
    unittest.main()

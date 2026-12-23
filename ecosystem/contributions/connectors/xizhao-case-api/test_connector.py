# -*- coding: utf-8 -*-
"""connector 自测入口：python test_connector.py（等价于 connector.py --self-test）。"""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from connector import _self_test  # noqa: E402

if __name__ == "__main__":
    sys.exit(_self_test())

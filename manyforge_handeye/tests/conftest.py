# SPDX-License-Identifier: Apache-2.0
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
# The package is imported from this checkout (its parent directory), the helpers from here.
sys.path.insert(0, str(HERE.parents[1]))
sys.path.insert(0, str(HERE))

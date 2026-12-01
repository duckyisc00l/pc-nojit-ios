"""Semantic corrections to upstream's lift64_cpu, applied after import (the upstream tree is not edited).

tools/lift64.py and tools/difftest.py both call apply(), so the differential test checks the very semantics the generated code uses.
"""
import re


def apply(cpu):
    """cpu: the imported lift64_cpu module."""
    # The packed compares cmp<pred>ps / cmp<pred>pd write all-ones/all-zeros masks to 4 (or 2) elements.
    # The SSE_CMP_RE that lift64_cpu imports from lift32_cpu is ^cmp(pred)(ss|sd|ps|pd)$, which sse() matches before
    # PACKED_CMP_RE, so the packed forms took the scalar branch: only element 0 was written, the others kept their old values
    # (measured by tools/difftest.py: cmpltps/cmpleps/cmpeqps/cmpltpd disagreed with the hardware).
    # The scalar pattern is narrowed to ss|sd, and the packed forms go to the existing PACKED_CMP_RE branch.
    cpu.SSE_CMP_RE = re.compile(r"^cmp(%s)(ss|sd)$" % "|".join(cpu.SSE_CMP_PRED))

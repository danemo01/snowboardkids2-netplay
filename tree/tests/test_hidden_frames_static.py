"""Static guard behind the hidden-frames design (ROLLBACK.md, README "Hidden frames").

Frame-step mode turns RT64's render-to-RAM readback off for the whole session, so the renderer never writes guest RAM and
a skipped display list cannot change RDRAM. A display list can still turn it back on (`gEXSetRenderToRAM`) or write a
version word into guest RAM (`gEXGetVersion`); the runtime's write counter is the dynamic proof and tripwire, this test
is the static one: nothing this repository injects into the game's display lists may contain those extended-GBI commands.
"""

from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[1]
FORBIDDEN = re.compile(r"gEXSetRenderToRAM|G_EX_SETRENDERTORAM|gEXGetVersion|RT64_HOOK_OP_GETVERSION|G_EX_VERSION")
SOURCE_SUFFIXES = {".c", ".h", ".cpp", ".hpp", ".cc", ".inc"}


class NoRenderToRamDisplayListCommands(unittest.TestCase):
    def test_patches_and_game_sources_never_emit_the_commands_that_make_rt64_write_guest_ram(self):
        scanned = 0
        for directory in ("patches", "src", "include", "mods"):
            base = ROOT / directory
            if not base.is_dir():
                continue
            for path in base.rglob("*"):
                if path.suffix not in SOURCE_SUFFIXES or not path.is_file():
                    continue
                scanned += 1
                text = path.read_text(encoding="utf-8", errors="replace")
                match = FORBIDDEN.search(text)
                self.assertIsNone(match, f"{path.relative_to(ROOT)} uses {match and match.group(0)}")
        self.assertGreater(scanned, 20, "the scan found almost nothing: the directory layout changed")

    def test_the_only_rt64_writes_into_guest_memory_are_the_two_counted_sites(self):
        """rt64's CPU writes into RDRAM are exactly the framebuffer readback and the version hook, both counted."""
        rt64 = ROOT / "lib" / "rt64" / "src"
        counter = "guestMemoryWrites().note("
        sites = {"hle/rt64_framebuffer.cpp": 1, "gbi/rt64_gbi_extended.cpp": 1}
        for relative, expected in sites.items():
            text = (rt64 / relative).read_text(encoding="utf-8", errors="replace")
            self.assertEqual(text.count(counter), expected, relative)
        # The readback call sites (rt64_state.cpp) reach RDRAM only through Framebuffer::copyNativeToRAM.
        state = (rt64 / "hle" / "rt64_state.cpp").read_text(encoding="utf-8", errors="replace")
        self.assertEqual(len(re.findall(r"copyNativeToRAM\(", state)), 2)


if __name__ == "__main__":
    unittest.main()

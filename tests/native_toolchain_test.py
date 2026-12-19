#!/usr/bin/env python3
"""Verify compiler commands for platforms unavailable on the current host."""
import unittest
from pathlib import Path

import native_toolchain as toolchain


class DriverCommands(unittest.TestCase):
    def command(self, compiler, language, system):
        return toolchain.compile_command(Path(compiler), Path('source file.c'),
                                         Path('sdk include'), Path('output/module.dll'), language, system)

    def test_msvc_and_clang_cl_c_and_cpp(self):
        for compiler in ('cl', 'cl.exe', 'clang-cl', 'clang-cl.exe'):
            for language, standard, forced in (('c', '/std:c11', '/TC'), ('c++', '/std:c++20', '/TP')):
                with self.subTest(compiler=compiler, language=language):
                    command = self.command(compiler, language, 'win32')
                    self.assertIn(standard, command)
                    self.assertIn(forced, command)
                    self.assertEqual('/EHsc' in command, language == 'c++')
                    self.assertIn('/LD', command)
                    self.assertIn('/MD', command)
                    self.assertIn('/Isdk include', command)
                    self.assertIn('/Fooutput/module.obj', command)
                    self.assertIn('/IMPLIB:output/module.lib', command)
                    self.assertNotIn('-fPIC', command)

    def test_gnu_clang_platform_link_modes(self):
        for system, linking, suffix in (('win32', '-shared', '.dll'), ('darwin', '-dynamiclib', '.dylib'),
                                       ('linux', '-shared', '.so')):
            with self.subTest(system=system):
                command = self.command('clang++', 'c++', system)
                self.assertIn('-std=c++20', command)
                self.assertIn(linking, command)
                self.assertEqual('-fPIC' in command, system == 'linux')
                self.assertEqual(toolchain.module_suffix(system), suffix)
                self.assertIn('source file.c', command)
                self.assertIn('sdk include', command)

    def test_c_has_no_cpp_flags(self):
        command = self.command('gcc', 'c', 'linux')
        self.assertIn('-std=c11', command)
        self.assertNotIn('-std=c++20', command)
        with self.assertRaises(ValueError):
            self.command('gcc', 'rust', 'linux')


if __name__ == '__main__':
    unittest.main()

"""Check Android INI inheritance with the native parser. Use an x64 VS developer prompt on Windows."""
import os
from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[3]
INI = ROOT / "externals/inih/inih"
CONFIG = ROOT / "src/android/app/src/main/jni/config.cpp"


def main():
    source = CONFIG.read_text(encoding="utf-8")
    start = source.index("template <typename Type>\nType Config::GetSettingFromKey")
    getter = source[start:source.index("bool Config::CompressCiaInstalls", start)]
    with tempfile.TemporaryDirectory() as temp:
        test = Path(temp) / "config_test.cpp"
        test.write_text(STUBS + getter.replace("Config::", "") + TEST, encoding="utf-8")
        sources = [test.name, INI / "cpp/INIReader.cpp", INI / "ini.c"]
        if os.name == "nt":
            command = ["cl.exe", "/nologo", "/EHsc", "/std:c++20", "/I", INI / "cpp"]
            exe = "config_test.exe"
        else:
            command = ["c++", "-std=c++20", "-I", INI / "cpp", "-o", "config_test"]
            exe = "config_test"
        subprocess.run(command + sources, cwd=temp, check=True)
        subprocess.run([Path(temp) / exe], cwd=temp, check=True)


STUBS = r"""
#include <INIReader.h>
#include <cstdio>
#include <map>
#include <optional>
#include <string>
#include <type_traits>

namespace Settings::Keys { constexpr auto shader_preset = "shader_preset"; }
std::map<std::string, std::string> default_android_values{{"use_native_execution", "false"},
                                                       {"volume", "1.0"}};
INIReader *android_config, *per_game_config;
"""

TEST = r"""
int main() {
    const std::string global = "[Core]\nuse_native_execution=true\n[Audio]\nvolume=0.35\n"
        "[Renderer]\nuse_vsync=false\nresolution_factor=4.25\npp_shader_name=Custom\nshader_preset=demo\n";
    INIReader base(global.data(), global.size());
    android_config = &base;
    int errors = 0;
    auto check = [&](const std::string& game, bool nce, bool vsync, float volume, float scale,
                     const char* shader, const char* preset) {
        INIReader layer(game.data(), game.size());
        per_game_config = &layer;
        const auto expect = [&](const char* key, bool ok) {
            if (!ok) {
                std::printf("FAIL %s with game file\n%s\n", key, game.c_str());
                ++errors;
            }
        };
        expect("parse", !layer.ParseError() && !base.ParseError());
        expect("NCE", GetSettingFromKey<bool>("Core", "use_native_execution", false) == nce);
        expect("vsync", GetSettingFromKey<bool>("Renderer", "use_vsync", true) == vsync);
        expect("volume", GetSettingFromKey<float>("Audio", "volume", 1.f) == volume);
        expect("scale", GetSettingFromKey<float>("Renderer", "resolution_factor", 1.f) == scale);
        expect("shader", GetSettingFromKey<std::string>("Renderer", "pp_shader_name", "off") == shader);
        expect("preset", GetSettingFromKey<std::string>("Renderer", "shader_preset", "") == preset);
    };
    check("[Renderer]\n", true, false, 0.35f, 4.25f, "Custom", "demo");
    check("[Core]\nuse_native_execution=\n[Audio]\nvolume=\n[Renderer]\nuse_vsync=\n"
          "resolution_factor=\npp_shader_name=\nshader_preset=\n", true, false, 0.35f, 4.25f, "Custom", "");
    check("[Core]\nuse_native_execution=false\n[Audio]\nvolume=0\n[Renderer]\nuse_vsync=1\n"
          "resolution_factor=0\npp_shader_name=test\nshader_preset=game\n", false, true, 0, 0, "test", "game");
    android_config = nullptr;
    check("[Core]\nuse_native_execution=\n", false, true, 1.f, 1, "off", "");
    if (errors) return 1;
    std::puts("PASS native INI missing, blank, explicit, default and empty shader preset");
}
"""


if __name__ == "__main__":
    main()

add_rules("mode.debug", "mode.release")

add_repositories("levimc-repo https://github.com/LiteLDev/xmake-repo.git")

option("target_type")
    set_default("client")
    set_showmenu(true)
    set_values("server", "client")
option_end()

-- add_requires("levilamina x.x.x") for a specific version
-- add_requires("levilamina develop") to use develop version
-- please note that you should add bdslibrary yourself if using dev version
-- The newest LeviLamina for this game version; CI falls back to a known-good one (LEVILAMINA_VERSION) when the
-- newest does not build.
add_requires("levilamina " .. (os.getenv("LEVILAMINA_VERSION") or "26.60.*"), {configs = {target_type = get_config("target_type")}})

add_requires("levibuildscript")
add_requires("imgui", {configs = {dx11 = true, dx12 = true}}) -- the mod's own menu, drawn over the whole game window

if not has_config("vs_runtime") then
    set_runtimes("MD")
end

target("SplitScreenMod")
    set_version("2.4.1")
    add_rules("@levibuildscript/linkrule")
    add_rules("@levibuildscript/modpacker")
    if is_plat("windows") then
        add_defines("NOMINMAX", "UNICODE", "_HAS_CXX23=1")
        set_exceptions("none") -- To avoid conflicts with /EHa.
        add_cxflags( "/EHa", "/utf-8", "/W4", "/w44265", "/w44289", "/w44296", "/w45263", "/w44738", "/w45204")
        add_cxflags(
            "/EHs",
            "-Wno-microsoft-cast",
            "-Wno-invalid-offsetof",
            "-Wno-c++2b-extensions",
            "-Wno-microsoft-include",
            "-Wno-overloaded-virtual",
            "-Wno-ignored-qualifiers",
            "-Wno-missing-field-initializers",
            "-Wno-potentially-evaluated-expression",
            "-Wno-pragma-system-header-outside-header",
            {tools = {"clang_cl"}}
        )
        set_toolchains("clang-cl")
    end
    add_packages("levilamina", "imgui")
    add_syslinks("user32", "winhttp", "shell32", "ole32", "d3d11", "d3d12", "dxgi", "windowscodecs", "GameInput")
    after_build(function (target) -- the pause-menu button's resource pack goes next to the dll
        local dest = path.join(os.projectdir(), "bin", target:name(), "resource_packs")
        os.tryrm(dest) -- copying onto an existing folder would nest it inside
        os.cp(path.join(os.projectdir(), "resource_packs"), dest)
    end)
    set_kind("shared")
    set_languages("c++20")
    set_symbols("debug")
    add_headerfiles("src/**.h")
    add_files("src/**.cpp")
    add_includedirs("src")
    if is_config("target_type", "server") then
    --  add_includedirs("src-server")
    --  add_files("src-server/**.cpp")
    else
    --  add_includedirs("src-client")
    --  add_files("src-client/**.cpp")
    end

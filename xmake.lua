set_xmakever("3.0.0")
includes("lib/commonlibf4")

set_project("fo4-unusuals")
set_version("0.2.1")
set_languages("c++23")
set_encodings("utf-8")
add_rules("mode.releasedbg")

target("fo4-unusuals", function()
    add_rules("commonlibf4.plugin", {
        name = "fo4-unusuals",
        author = "you",
        description = "Unusual-style effects for vanity hats"
    })
    add_files("src/*.cpp")
    add_headerfiles("src/*.h")
end)

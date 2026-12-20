local file = assert(io.open(assert(arg[1]), "rb"))
local source = file:read("*a"):gsub("\r\n", "\n")
file:close()
local body = assert(source:match("\n(local function append_dolby_vision.-\nend)\n"))
local decoder_output = assert(source:match("\n(local function append_decoder_output.-\nend)\n"))
local decoder = assert(source:match("\n(local function append_decoder%(s, track%).-\nend)\n"))
local compile = loadstring or load
local factory = assert(compile("return function(mp, append, format)\n" .. body .. "\n" ..
                              decoder_output .. "\n" .. decoder ..
                              "\nreturn append_dolby_vision, append_decoder_output, append_decoder\nend"))()

local properties = {}
local function get_property(name)
    return properties[name]
end
local function append(page, value, options)
    page[options.prefix] = value
end
local add_dolby_vision, add_decoder_output, add_decoder =
    factory({get_property_native=get_property, get_property=get_property}, append, string.format)

local function route(source_profile, profile, decoder)
    local page = {}
    add_dolby_vision(page, {decoder=decoder,
                           ["source-dolby-vision-profile"]=source_profile,
                           ["dolby-vision-profile"]=profile})
    return page["Dolby Vision:"] or "", page
end

properties["current-vo"] = "gpu-next"
assert(route(nil, 7) == "P7")
properties["dolby-vision-fel-info"] = {
    ["bl-decoder"]="hevc_mediacodec", ["el-decoder"]="hevc_mediacodec", ["rendered-frames"]=53,
}
assert(route(nil, 7) == "P7 FEL · Dual MediaCodec")
properties["current-gpu-context"] = "android"
assert(route(nil, 7) == "P7 FEL · Dual MediaCodec + OpenGL ES")
properties["current-gpu-context"] = "androidvk"
local active, fel = route(nil, 7)
assert(active == "P7 FEL · Dual MediaCodec + Vulkan")
assert(fel["BL Decoder:"] == "hevc_mediacodec")
assert(fel["EL Decoder:"] == "hevc_mediacodec")
assert(fel["FEL Frames:"] == 53)
properties["dolby-vision-fel-info"] = nil
properties["dolby-vision-fel-output"] = "zero-residual"
local zero, mel = route(nil, 7)
assert(zero == "P7 · Zero residual · Dual MediaCodec + Vulkan")
assert(mel["FEL Frames:"] == nil and mel["FEL Fallback:"] == nil)
properties["dolby-vision-fel-output"] = "hdr10"
local base, gap = route(nil, 7)
assert(base == "P7 → HDR10 (BL)")
assert(gap["FEL Fallback:"] == "No matching Dolby Vision metadata")
properties["dolby-vision-fel-output"] = "p81"
assert(route(nil, 7) == "P7 → P8.1")
properties["dolby-vision-fel-output"] = nil
properties["current-gpu-context"] = nil
assert(route(7, 8) == "P7 → P8.1")
assert(route(7, nil) == "P7 → HDR10 (BL)")
assert(route(nil, 5) == "P5")
properties["vo-configured"] = true
properties["current-gpu-context"] = "androidvk"
properties["hwdec-current"] = "mediacodec"
properties["video-target-params"] = {gamma="pq"}
properties["dolby-vision-p5-fallback-reason"] = "Vulkan output failed"
local vk, vk_page = route(nil, 5)
assert(vk == "P5 · mediacodec + Vulkan → pq")
assert(vk_page["P5 Fallback:"] == nil)
properties["current-gpu-context"] = "android"
properties["hwdec-current"] = "no"
properties["video-target-params"] = nil
local gl, gl_page = route(nil, 5)
assert(gl == "P5 · FFmpeg + OpenGL ES")
assert(gl_page["P5 Fallback:"] == "Vulkan output failed")
properties["vo-configured"] = nil
properties["current-gpu-context"] = nil
properties["hwdec-current"] = nil
properties["dolby-vision-p5-fallback-reason"] = nil
assert(route(nil, nil) == "")
local preserved, inactive = route(nil, 7)
assert(preserved == "P7")
assert(inactive["FEL Frames:"] == nil)
properties["current-vo"] = "mediacodec_embed"
properties["vo-configured"] = true
assert(route(nil, 7) == "P7")
assert(route(nil, 7, "hevc_mediacodec") == "P7 Native (MediaCodec)")
assert(route(7, 8, "hevc_mediacodec") == "P7 → P8.1")
assert(source:match("local function add_video%(s%).-append_dolby_vision%(s, track%)"))
local page = {}
add_decoder_output(page)
assert(page["Decoder Output:"] == nil)
properties["video-dec-params"] = {pixelformat="p010", primaries="bt.2020", gamma="pq"}
add_decoder_output(page)
assert(page["Decoder Output:"] == "p010 / bt.2020 / pq")
add_decoder(page, {decoder="hevc_mediacodec", ["decoder-component"]="c2.qti.hevc.decoder"})
assert(page["Decoder:"] == "c2.qti.hevc.decoder")
add_decoder(page, {decoder="hevc"})
assert(page["Decoder:"] == "hevc")

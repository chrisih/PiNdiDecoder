from pathlib import Path
src = (Path(__file__).resolve().parent.parent / "receive.cpp").read_text(encoding="utf-8")
def replace(old, new):
    global src
    if src.count(old) != 1:
        raise ValueError(f"Unexpected source around {old!r}")
    src = src.replace(old, new)

replace("receiver_stats packets=%u sdk_video_drops=%lld queue_video=%zu\\n", "receiver_stats packets=%u sdk_video_drops=%lld queue_video=%zu connections=%d\\n")
replace("count,(long long)dropped.video_frames,output.depth());", "count,(long long)dropped.video_frames,output.depth(),NDIlib_recv_get_no_connections(receiver));")
replace("            nextStats=Clock::now()+std::chrono::seconds(1);", "            nextStats=Clock::now()+std::chrono::milliseconds(200);")
replace("        if(valid) {", """        if(valid && elapsed>=8 && std::getenv("PINDI_TEST_VIDEO_SILENCE")) {
            NDIlib_recv_free_video_v2(receiver,&video);
            continue;
        }
        if(valid) {""")
Path(__file__).with_name("receive-test.cpp").write_text(src, encoding="utf-8")

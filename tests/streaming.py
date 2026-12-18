"""Run from x64 Developer PowerShell with python tests/streaming.py ffmpeg.exe [--codecs | --wpf | --webcore].
Close the WPF test window after the HLS sample to print all results.
"""
from functools import partial
import os
import shutil
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from subprocess import run
from sys import argv
from tempfile import TemporaryDirectory
from threading import Thread

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "out"
OUT.mkdir(exist_ok=True)
ffmpeg = next((a for a in argv[1:] if not a.startswith("--")), "ffmpeg")


def generate(*args):
    run([ffmpeg, "-loglevel", "error", "-nostdin", *args], check=True, timeout=90)


def main():
    wpf = "--wpf" in argv
    integrated = "--webcore" in argv or wpf
    sdk = ROOT / "tools-local/ffmpeg/ffmpeg-master-latest-win64-lgpl-shared"
    if not integrated:
        os.environ["LIB"] = str(sdk / "lib") + os.pathsep + os.environ.get("LIB", "")
        os.environ["PATH"] = str(sdk / "bin") + os.pathsep + os.environ["PATH"]
        # The standalone bridge checks retained CPU pixels. --webcore checks the GPU path.
        os.environ["NEBULA_RASTER"] = "1"
        if "--codecs" in argv:
            os.environ["NEBULA_FFMPEG_AVC"] = "1"
    if not integrated:
        run(["cl", "/nologo", "/std:c++20", "/EHsc", ROOT / "tests/frame-clock.cpp"], cwd=OUT, check=True)
        run([OUT / "frame-clock.exe"], check=True, timeout=10)
    for name in (() if integrated else ("mse", "adaptive", "bridge", "direct")):
        extra = ["/DNOMINMAX", "/I" + str(sdk / "include"), ROOT / "media" / "NebulaBridge.cpp"] if name == "bridge" else []
        run(["cl", "/nologo", "/std:c++20", "/bigobj", "/EHsc", "/W3", "/O2",
             ROOT / "tests" / (name + ".cpp"), *extra, "windowsapp.lib", "d3d11.lib", "user32.lib"],
            cwd=OUT, check=True, timeout=180)
    with TemporaryDirectory(dir=OUT) as dirname:
        directory = Path(dirname)
        video = directory / "video.mp4"
        audio = directory / "audio.mp4"
        frag = ["-movflags", "empty_moov+frag_keyframe+default_base_moof", "-frag_duration", "1000000"]
        generate("-f", "lavfi", "-i", "testsrc2=size=1920x1080:rate=30:duration=30",
                 "-c:v", "libx264", "-preset", "ultrafast", "-threads", "2", "-g", "60", *frag, video)
        generate("-f", "lavfi", "-i", "sine=frequency=440:duration=30", "-c:a", "aac", *frag, audio)
        if integrated or "--codecs" in argv:
            for codec, output in [("libvpx-vp9","vp9.webm"),("libaom-av1","av1.mp4")]:
                generate("-f","lavfi","-i","testsrc=size=1920x1080:rate=30:duration=7",
                         "-pix_fmt","yuv420p","-threads","4","-c:v",codec,"-cpu-used","8",
                         *(["-deadline","realtime"] if output.endswith("webm") else ["-usage","realtime",*frag]),
                         "-g","30",directory/output)
        if not integrated:
            run([OUT / "mse.exe", video, audio], check=True, timeout=40)
            run([OUT / "bridge.exe", video, audio], check=True, timeout=40)
            if "--codecs" in argv:
                generate("-i", video, "-t", "8", "-c:v", "libx265", "-preset", "ultrafast",
                         "-x265-params", "pools=4:log-level=error", "-tag:v", "hvc1", "-g", "30",
                         *frag, directory / "hevc.mp4")
                for filename, mime in [("hevc.mp4", 'video/mp4; codecs="hvc1.1.6.L120.B0"'),
                                       ("vp9.webm", 'video/webm; codecs="vp9"'),
                                       ("av1.mp4", 'video/mp4; codecs="av01.0.08M.08"')]:
                    print(filename, flush=True)
                    run([OUT / "bridge.exe", directory / filename, audio, mime], check=True, timeout=40)
        generate("-i", video, "-i", audio, "-t", "10", "-c", "copy", "-f", "hls",
                 "-hls_time", "2", "-hls_playlist_type", "vod", directory / "index.m3u8")
        shutil.copy(ROOT / "tests/webcore.html", directory)
        if wpf:
            repo = ROOT.parent / "orion-windows"
            output = repo / ".artifacts/wpfQA"
            run(["dotnet", "build", "OrionCE/OrionCE.csproj", "-c", "Release", "-p:Platform=x64",
                 "-p:DefineConstants=MEDIA_QA", "-o", output], cwd=repo, check=True)
            shutil.copy(repo / "scripts/wpf-video.html", directory / "video.html")
            shutil.copy(repo / "scripts/wpf-formats.html", directory / "index.html")
            for ext in ("jpg","webp","png","bmp","gif","avif"):
                generate("-f","lavfi","-i","testsrc=size=96x64","-frames:v","1",directory / ("img."+ext))
            for ext in ("wav","flac","mp3","m4a","opus","ogg"):
                generate("-f","lavfi","-i","sine=duration=1",directory / ("tone."+ext))
            generate("-i",video,"-t","8","-c:v","libx265","-preset","ultrafast","-tag:v","hvc1",
                     "-g","30",*frag,directory / "hevc.mp4")
            generate("-f","lavfi","-i","testsrc2=size=3840x2160:rate=30:duration=8","-c:v","libx264",
                     "-preset","ultrafast","-threads","4","-g","30",*frag,directory / "uhd.mp4")
        handler = partial(SimpleHTTPRequestHandler, directory=dirname)
        with ThreadingHTTPServer(("127.0.0.1", 0), handler) as server:
            Thread(target=server.serve_forever, daemon=True).start()
            try:
                if wpf:
                    log = output / "MediaTestProfile/startup.log"
                    offset = log.stat().st_size if log.exists() else 0
                    run([output / "OrionCE.exe", f"http://127.0.0.1:{server.server_port}/"], check=True)
                    report = log.read_bytes()[offset:].decode("utf8", "replace")
                    for line in report.splitlines():
                        if "WK TITLE" in line:
                            print(line)
                    expected = "jpg webp png bmp gif avif wav flac mp3 m4a opus ogg mse hevc uhd vp9 av1 hls"
                    missing = [name for name in expected.split() if ": PASS " + name not in report]
                    if missing:
                        raise RuntimeError(f"Failed or missing WPF tests: {missing}")
                    return
                if integrated:
                    env = dict(os.environ, NEBULA_TEST_PORT=str(server.server_port),
                               NEBULA_YOUTUBE_CHECK="0", NEBULA_GPU_CHECK="0")
                    run(["pwsh", "-NoProfile", "-File", "scripts/test-orionce.ps1"],
                        cwd=ROOT.parent / "orion-windows", env=env, check=True, timeout=285)
                    return
                failures = []
                for name in ("direct", "adaptive", "bridge"):
                    url = f"http://127.0.0.1:{server.server_port}/index.m3u8"
                    result = run([OUT / (name + ".exe"), url], timeout=25)
                    if result.returncode:
                        failures.append((name, result.returncode))
                if failures:
                    raise RuntimeError(f"HLS checks failed {failures}")
            finally:
                server.shutdown()


if __name__ == "__main__":
    main()

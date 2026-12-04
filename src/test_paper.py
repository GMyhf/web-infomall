#!/usr/bin/env python3
"""T-018: newspaper page-label records load under synthetic URLs and are served.

Builds a tiny GB18030 .dat file by hand, runs the real loader and server, and
checks the whole path: which labels are accepted, the URL each one gets, the
/paper issue page (grouping, order, navigation) and replay of one article.
"""

import subprocess
import tempfile
import urllib.parse
from pathlib import Path

from test_http_server import exchange, reserve_port, split_response, wait_until_ready

SRC = Path(__file__).resolve().parent
HOST = "paper.infomall.invalid"


def label(y, m, d, page):
    return f"{y}年{m}月{d}日-{page}版"


# (id, time, url-field, title).  Titles are unique so each check can name one.
RECORDS = [
    (1500000003, "19960104", label("1996", "01", "04", "4"), "第四版乙篇"),
    (1500000001, "19960104", label("1996", "01", "04", "4"), "第四版甲篇"),
    (1500000002, "19960104", label("1996", "01", "04", "10"), "第十版文章"),
    (1500000010, "19960105", label("1996", "01", "05", "1"), "次日头版"),
    # Indexed, but its data file is deleted after loading: must not be listed.
    (1500000030, "19960201", label("1996", "02", "01", "1"), "数据已丢失"),
    # Rejected: label date disagrees with the record's own date.
    (1500000020, "19960106", label("1996", "01", "07", "2"), "日期不符"),
    # Rejected: not the exact label shape (one-digit month).
    (1500000021, "19960104", "1996年1月04日-3版", "格式不符"),
    # Accepted: 2008 onward the source zero-pads the page; "03" is page 3.
    (1500000022, "19960104", label("1996", "01", "04", "03"), "补零的第三版"),
    # Rejected: there is no page 0.
    (1500000023, "19960104", label("1996", "01", "04", "00"), "零版"),
    # An ordinary web page alongside them.
    (42, "19960104", "http://www.example.test/news/1.html", "普通网页"),
    # Same host, but outside the synthetic URL namespace.
    (43, "00010101", f"http://{HOST}/ordinary", "非版面网址"),
    (44, "09991231", label("0999", "12", "31", "1"), "早期版面"),
]


def write_dat(path):
    out = bytearray()
    for rid, time_, url, title in RECORDS:
        for key, value in (("id", str(rid)), ("time", time_), ("url", url),
                           ("title", title), ("body", title + "的正文。")):
            out += f"{key}=".encode() + value.encode("gb18030") + b"\x1e\n"
        out += b"\x1f\n"
    path.write_bytes(bytes(out))


def get(port, target):
    raw = exchange(port, f"GET {target} HTTP/1.1\r\nHost: localhost\r\n"
                         f"Connection: close\r\n\r\n".encode())
    head, _, body = split_response(raw)
    return int(head.split(b" ")[1]), body.decode("utf-8", "replace")


def paper_url(date, page, rid):
    return f"http://{HOST}/{date[:4]}/{date[4:6]}/{date[6:]}/{page}/{rid}"


def main():
    with tempfile.TemporaryDirectory(prefix="web-infomall-paper-test-") as tmp:
        dat_dir = Path(tmp) / "dat"
        dat_dir.mkdir()
        write_dat(dat_dir / "dat0")
        archive = Path(tmp) / "archive"
        loaded = subprocess.run([str(SRC / "load"), str(dat_dir), str(archive), "--all"],
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        # The rejected records taint the source (exit 2), as designed; the
        # index is still published.
        assert loaded.returncode == 2, loaded.stdout
        assert "Loaded 9 articles" in loaded.stdout, loaded.stdout
        assert f"including 7 newspaper page-label articles under http://{HOST}/" in loaded.stdout
        assert loaded.stdout.count("Invalid date or URL") == 3, loaded.stdout

        for lost in (archive / "data" / "199602").iterdir():
            lost.unlink()

        port = reserve_port()
        proc = subprocess.Popen([str(SRC / "serve"), str(archive / "data"),
                                 str(archive / "index"), str(port), "--trusted-proxy-hops", "0"],
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            wait_until_ready(proc, port)

            status, body = get(port, "/paper?d=19960104")
            assert status == 200, status
            assert "共 4 篇" in body, body
            # Pages in numeric order (3, 4, 10 -- not text order); ids ascending within a page.
            order = [body.index(t) for t in ("第 3 版", "补零的第三版", "第 4 版", "第四版甲篇",
                                             "第四版乙篇", "第 10 版", "第十版文章")]
            assert order == sorted(order), order
            assert paper_url("19960104", "3", 1500000022) in body     # "03" -> page 3
            for t in ("日期不符", "格式不符", "零版", "普通网页", "次日头版"):
                assert t not in body, t
            assert "/paper?d=19960105" in body                 # next issue
            assert "/paper?d=09991231" in body                  # previous issue
            # server.cpp's url_encode leaves '/' and ':' as they are.
            link = ('href="/replay?url=' + urllib.parse.quote(paper_url("19960104", "4", 1500000001),
                                                              safe="/:") + '&date=19960104"')
            assert link in body, link

            status, body = get(port, "/paper?d=1996-01-05")
            assert status == 200 and "次日头版" in body and "/paper?d=19960104" in body

            status, body = get(port, "/paper")                  # defaults to the first issue
            assert status == 200 and "早期版面" in body
            assert 'value="0999-12-31"' in body and 'min="0999-12-31"' in body
            assert "/paper?d=09990101" in body and "&date=09991231" in body
            assert "上一期" not in body and "非版面网址" not in body
            status, body = get(port, "/paper?d=09991231")
            assert status == 200 and "早期版面" in body

            status, body = get(port, "/paper?d=19960110")       # no issue that day
            assert status == 200 and "没有版面文章" in body and "/paper?d=19960105" in body

            status, body = get(port, "/paper?d=19960201")      # index entry, no data
            assert status == 200 and "数据已丢失" not in body and "没有版面文章" in body
            assert "（无标题）" not in body

            status, _ = get(port, "/paper?d=1996-13-01")
            assert status == 400

            target = "/replay?url=" + urllib.parse.quote(paper_url("19960104", "10", 1500000002), safe="")
            status, body = get(port, target)
            assert status == 200 and "第十版文章" in body, status

            # A rejected record got no address at all.
            target = "/replay?url=" + urllib.parse.quote(paper_url("19960107", "2", 1500000020), safe="")
            status, body = get(port, target)
            assert "日期不符" not in body

            status, body = get(port, "/")
            assert status == 200 and 'href="/paper"' in body
        finally:
            proc.terminate()
            proc.wait(timeout=10)
    print("PASS: newspaper page-label loading, /paper issue page and replay")


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""
Compiles web pages into a C file for lwIP httpd's read-only filesystem (fs.c
includes it through HTTPD_FSDATA_FILE).

    makefsdata.py <output.inc> <file>...

Each file is served at /<file name>. Its HTTP response headers are stored with
it. .json files go through SSI (their <!--#tag--> markers are filled in when
served), so they get no Content-Length. 404.html is served with status 404.
"""
import os
import sys

CONTENT_TYPES = {
    ".html": "text/html",
    ".json": "application/json",
    ".css": "text/css",
    ".js": "application/javascript",
    ".txt": "text/plain",
}


def c_bytes(data):
    lines = []
    for i in range(0, len(data), 16):
        lines.append("    " + ",".join("0x%02x" % b for b in data[i:i + 16]) + ",")
    return "\n".join(lines)


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    out_path, files = sys.argv[1], sys.argv[2:]
    out = ['#include "lwip/apps/fs.h"', ""]
    entries = []

    for path in files:
        base = os.path.basename(path)
        ext = os.path.splitext(base)[1].lower()
        ident = base.replace(".", "_").replace("-", "_")
        name = ("/" + base).encode() + b"\0"
        body = open(path, "rb").read()
        ssi = ext == ".json"

        status = "404 File not found" if base == "404.html" else "200 OK"
        headers = "HTTP/1.0 %s\r\nServer: lwIP/2.2.0\r\n" % status
        if not ssi:
            headers += "Content-Length: %d\r\n" % len(body)
        headers += "Content-Type: %s\r\n\r\n" % CONTENT_TYPES.get(ext, "application/octet-stream")

        out.append("static const unsigned char data_%s[] = {" % ident)
        out.append("    /* %s */" % ("/" + base))
        out.append(c_bytes(name + headers.encode() + body))
        out.append("};")
        out.append("")
        flags = "FS_FILE_FLAGS_HEADER_INCLUDED | " + (
            "FS_FILE_FLAGS_SSI" if ssi else "FS_FILE_FLAGS_HEADER_PERSISTENT")
        entries.append((ident, len(name), flags))

    prev = "NULL"
    for ident, name_len, flags in entries:
        out.append("const struct fsdata_file file_%s[] = {{" % ident)
        out.append("    %s," % prev)
        out.append("    data_%s," % ident)
        out.append("    data_%s + %d," % (ident, name_len))
        out.append("    sizeof(data_%s) - %d," % (ident, name_len))
        out.append("    %s," % flags)
        out.append("}};")
        out.append("")
        prev = "file_%s" % ident

    out.append("#define FS_ROOT file_%s" % entries[-1][0])
    out.append("#define FS_NUMFILES %d" % len(entries))
    out.append("")
    with open(out_path, "w") as f:
        f.write("\n".join(out))


if __name__ == "__main__":
    main()

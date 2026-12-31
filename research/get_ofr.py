"""Follow the link on OptimFROG's download page, check the pinned SHA-1, and unpack. Usage: get_ofr.py <file name> <sha1> <folder>"""
import hashlib, io, re, sys, urllib.parse, urllib.request, zipfile
name, sha1, out = sys.argv[1:4]
page = "http://losslessaudio.org/Downloads.php"
html = urllib.request.urlopen(page, timeout=60).read().decode("latin1")
href = next(h for h in re.findall(r'href="([^"]+)"', html) if h.endswith("/" + name))
req = urllib.request.Request(urllib.parse.urljoin(page, href), headers={"Referer": page})
data = urllib.request.urlopen(req, timeout=120).read()
got = hashlib.sha1(data).hexdigest()
print(name, len(data), got)
if got != sha1:
    print(data[:300]); sys.exit("wrong SHA-1")
zipfile.ZipFile(io.BytesIO(data)).extractall(out)

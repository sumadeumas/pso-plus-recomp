"""Write a .gp4 package project (the file list PkgTool builds a PS4 .pkg from)."""
import time
from xml.sax.saxutils import quoteattr


def write_gp4(path, content_id, files):
    """files: list of (path inside the package, source path)."""
    tree = {}
    for targ, _ in files:
        node = tree
        for part in targ.split("/")[:-1]:
            node = node.setdefault(part, {})

    def dirs(node, depth):
        out = []
        pad = "\t" * depth
        for name in sorted(node):
            if node[name]:
                out.append("%s<dir targ_name=%s>" % (pad, quoteattr(name)))
                out.extend(dirs(node[name], depth + 1))
                out.append("%s</dir>" % pad)
            else:
                out.append("%s<dir targ_name=%s />" % (pad, quoteattr(name)))
        return out

    x = ['<?xml version="1.0"?>',
         '<psproject xmlns:xsd="http://www.w3.org/2001/XMLSchema" '
         'xmlns:xsi="http://www.w3.org/2001/XMLSchema-instance" fmt="gp4" version="1000">',
         "\t<volume>",
         "\t\t<volume_type>pkg_ps4_app</volume_type>",
         "\t\t<volume_id>PS4VOLUME</volume_id>",
         "\t\t<volume_ts>%s</volume_ts>" % time.strftime("%Y-%m-%d %H:%M:%S"),
         '\t\t<package content_id="%s" passcode="%s" storage_type="digital50" app_type="full" />'
         % (content_id, "0" * 32),
         '\t\t<chunk_info chunk_count="1" scenario_count="1">',
         "\t\t\t<chunks>",
         '\t\t\t\t<chunk id="0" layer_no="0" label="Chunk #0" />',
         "\t\t\t</chunks>",
         '\t\t\t<scenarios default_id="0">',
         '\t\t\t\t<scenario id="0" type="sp" initial_chunk_count="1" label="Scenario #0">0</scenario>',
         "\t\t\t</scenarios>",
         "\t\t</chunk_info>",
         "\t</volume>",
         '\t<files img_no="0">']
    for targ, orig in files:
        x.append("\t\t<file targ_path=%s orig_path=%s />" % (quoteattr(targ), quoteattr(orig.replace("\\", "/"))))
    x += ["\t</files>", "\t<rootdir>"] + dirs(tree, 2) + ["\t</rootdir>", "</psproject>", ""]
    open(path, "w", encoding="utf-8", newline="\n").write("\n".join(x))

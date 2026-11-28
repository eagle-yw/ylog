#!/usr/bin/env python3
"""把 FlameGraph 折叠栈 (folded) 渲染为独立、可交互的 SVG 火焰图。

只用标准库，不依赖 FlameGraph 的 Perl 脚本或网络；未知符号在可选的情况下
调用系统 addr2line 解析（缺失时保留 [模块 + 偏移]）。

用法:
    flamegraph.py <folded 文件> <svg 输出> [--binary 被测程序] [--title 标题]
                  [--width 像素] [--palette hash|hot] [--top N] [--no-resolve]

折叠栈格式: 每行 "root;child;leaf <样本数>"，由 bench_profile 生成。

产出的 SVG 自带脚本：悬停显示完整函数名与自身/子树耗时，点击下钻缩放，
搜索高亮并回车定位到匹配的最近公共祖先。用 <img> 嵌入或禁用脚本时退化为
静态火焰图。
"""

import argparse
import bisect
import gzip
import html
import json
import os
import re
import shutil
import subprocess
import sys
import urllib.error
import urllib.request

# 版式：标题、说明、工具条、百分比坐标轴之后才是火焰图层。
FRAME_HEIGHT = 18
TOP_ROW_HEIGHT = 18
LEFT_MARGIN = 12
RIGHT_MARGIN = 12
TOOLBAR_Y = 44
TOOLBAR_HEIGHT = 88
AXIS_HEIGHT = 16
GRAPH_TOP = TOOLBAR_Y + TOOLBAR_HEIGHT + 8 + AXIS_HEIGHT

UNRESOLVED = re.compile(r"^\[(?P<module>[^\]]+) \+ 0x(?P<offset>[0-9a-fA-F]+)\]$")

# 符号区间外、但离符号起点不超过该距离时，才给出带 ~ 的近似名。
GUESS_WINDOW = 0x100

# 用户级调试信息缓存：debuginfod 拉取的独立 .debug 文件放在这里，免 root。
DEBUG_CACHE = os.path.join(os.path.expanduser("~"), ".cache", "ylog-flamegraph", "debug")

SCRIPT = r"""
(function () {
  "use strict";
  var payload = JSON.parse(document.getElementById("fg-data").textContent);
  var DATA = payload.tree;
  var G = payload.geom;
  var total = payload.total;

  var framesGroup = document.getElementById("fg-frames");
  var uiGroup = document.getElementById("fg-ui");
  if (!framesGroup || !uiGroup) return;

  var SVGNS = "http://www.w3.org/2000/svg";
  var XHTMLNS = "http://www.w3.org/1999/xhtml";
  var BTN = "padding:3px 8px;border:1px solid #bbb;border-radius:4px;" +
            "background:#fff;font:12px system-ui,sans-serif;cursor:pointer;";

  var stack = [DATA];
  var query = "";
  var searchInput = null;
  var statusEl = null;
  var matchEl = null;

  // 父指针用于把搜索命中收缩到最近的公共祖先。
  var parentOf = new Map();
  (function buildParents(node) {
    for (var i = 0; i < node.children.length; i++) {
      parentOf.set(node.children[i], node);
      buildParents(node.children[i]);
    }
  })(DATA);

  function svg(tag, attrs) {
    var element = document.createElementNS(SVGNS, tag);
    if (attrs) {
      for (var key in attrs) element.setAttribute(key, attrs[key]);
    }
    return element;
  }

  function xhtml(tag, attrs) {
    var element = document.createElementNS(XHTMLNS, tag);
    if (attrs) {
      for (var key in attrs) element.setAttribute(key, attrs[key]);
    }
    return element;
  }

  function colorFor(name) {
    var digest = 2166136261;
    for (var i = 0; i < name.length; i++) {
      digest = Math.imul(digest ^ name.charCodeAt(i), 16777619) >>> 0;
    }
    if (G.palette === "hot") {
      return "hsl(" + (10 + digest % 45) + ", 75%, " + (55 + digest % 15) + "%)";
    }
    return "hsl(" + (digest % 360) + ", 60%, 66%)";
  }

  function percent(value) {
    return (100 * value / total).toFixed(1) + "%";
  }

  function describe(node) {
    var own = node.value;
    for (var i = 0; i < node.children.length; i++) own -= node.children[i].value;
    return node.name + "  ·  自身 " + own + " 样本 (" + percent(own) +
           ")，含子树 " + node.value + " 样本 (" + percent(node.value) + ")";
  }

  function pathLabel() {
    var parts = [];
    for (var i = 0; i < stack.length; i++) parts.push(stack[i].name || "全部");
    return "视图：" + parts.join(" › ");
  }

  function updateStatus() {
    if (!statusEl) return;
    statusEl.textContent = pathLabel();
    statusEl.setAttribute("title", pathLabel());
  }

  function matchesIn(node, needle) {
    var result = [];
    var wanted = needle.toLowerCase();
    (function walk(current) {
      for (var i = 0; i < current.children.length; i++) {
        var child = current.children[i];
        if (child.children.length > 0 && child.name.toLowerCase().indexOf(wanted) >= 0) {
          result.push(child);
        }
        walk(child);
      }
    })(node);
    return result;
  }

  function chainOf(node) {
    var chain = [];
    var current = node;
    while (current) {
      chain.push(current);
      current = parentOf.get(current);
    }
    return chain;
  }

  function commonAncestor(nodes) {
    if (!nodes.length) return null;
    var common = chainOf(nodes[0]);
    for (var i = 1; i < nodes.length; i++) {
      var present = new Set(chainOf(nodes[i]));
      common = common.filter(function (node) { return present.has(node); });
      if (!common.length) return null;
    }
    return common.length ? common[0] : null;
  }

  function layout(node, x, width, depth, parents, out) {
    for (var i = 0; i < node.children.length; i++) {
      var child = node.children[i];
      var childWidth = width * child.value / node.value;
      out.push({x: x, depth: depth, w: childWidth, node: child, parents: parents});
      layout(child, x, childWidth, depth + 1, parents.concat([child]), out);
      x += childWidth;
    }
  }

  // 按实际渲染宽度二分查找能放下的最长前缀，避免函数名被粗放截断。
  function fitText(textElement, name, maxWidth) {
    textElement.textContent = "";
    if (maxWidth < 14) return;
    textElement.textContent = name;
    if (textElement.getComputedTextLength() <= maxWidth) return;
    var lo = 0;
    var hi = name.length;
    var best = 0;
    while (lo <= hi) {
      var mid = (lo + hi) >> 1;
      textElement.textContent = name.slice(0, mid) + "\u2026";
      if (textElement.getComputedTextLength() <= maxWidth) {
        best = mid;
        lo = mid + 1;
      } else {
        hi = mid - 1;
      }
    }
    textElement.textContent = best > 0 ? name.slice(0, best) + "\u2026" : "";
  }

  function restoreOpacity() {
    var wanted = query ? query.toLowerCase() : "";
    var children = framesGroup.childNodes;
    for (var i = 0; i < children.length; i++) {
      var name = children[i].__node.name.toLowerCase();
      var dim = wanted && name.indexOf(wanted) < 0;
      children[i].setAttribute("opacity", dim ? "0.28" : "1");
    }
  }

  function bindHover(element, frame) {
    var path = new Set(frame.parents.concat([frame.node]));
    element.addEventListener("mouseenter", function () {
      if (statusEl) statusEl.textContent = describe(frame.node);
      var children = framesGroup.childNodes;
      for (var i = 0; i < children.length; i++) {
        children[i].setAttribute("opacity", path.has(children[i].__node) ? "1" : "0.28");
      }
    });
    element.addEventListener("mouseleave", function () {
      updateStatus();
      restoreOpacity();
    });
  }

  function zoomTo(node) {
    if (!node || node.children.length === 0) return;
    stack.push(node);
    render();
  }

  function zoomUp() {
    if (stack.length > 1) {
      stack.pop();
      render();
    }
  }

  function resetView() {
    stack = [DATA];
    query = "";
    if (searchInput) searchInput.value = "";
    render();
  }

  function render() {
    framesGroup.textContent = "";
    var current = stack[stack.length - 1];
    var frames = [];
    layout(current, 0, G.plotWidth, 0, [], frames);

    var wanted = query ? query.toLowerCase() : "";
    var matches = 0;

    for (var i = 0; i < frames.length; i++) {
      var frame = frames[i];
      if (frame.w < 0.5) continue;

      var group = svg("g", {style: "cursor:pointer;"});
      group.__node = frame.node;
      var isMatch = wanted && frame.node.name.toLowerCase().indexOf(wanted) >= 0;
      if (isMatch) matches++;

      // 根（外层入口）贴底，越往里调用越频繁的帧越靠上，向上生长成火焰。
      var rowY = (G.rows - 1 - frame.depth) * G.frameHeight;
      var rect = svg("rect", {
        x: frame.x.toFixed(2),
        y: rowY,
        width: Math.max(frame.w - 0.5, 0.6).toFixed(2),
        height: G.frameHeight - 1,
        fill: colorFor(frame.node.name),
        stroke: "#ffffff",
        "stroke-width": 1
      });
      var text = svg("text", {
        x: (frame.x + 4).toFixed(2),
        y: rowY + G.frameHeight - 6,
        "font-size": 11,
        fill: "#1b1b1b"
      });
      var title = svg("title", {});
      title.textContent = describe(frame.node);

      if (wanted && !isMatch) group.setAttribute("opacity", "0.28");
      if (isMatch) {
        rect.setAttribute("stroke", "#c0392b");
        rect.setAttribute("stroke-width", "2");
      }

      group.appendChild(title);
      group.appendChild(rect);
      group.appendChild(text);
      bindHover(group, frame);
      group.addEventListener("click", (function (node) {
        return function (event) {
          event.stopPropagation();
          zoomTo(node);
        };
      })(frame.node));

      framesGroup.appendChild(group);
      fitText(text, frame.node.name, frame.w - 10);
    }

    if (matchEl) {
      matchEl.textContent = wanted ? "匹配 " + matches + " 帧" : "";
    }
    updateStatus();
  }

  function locateMatches() {
    var matches = matchesIn(stack[stack.length - 1], query);
    if (!matches.length) {
      if (matchEl) matchEl.textContent = "无匹配";
      return;
    }
    var ancestor = commonAncestor(matches);
    var current = stack[stack.length - 1];
    if (ancestor && ancestor !== current && ancestor.children.length > 0) {
      stack.push(ancestor);
      render();
    } else {
      render();
    }
  }

  function buildToolbar() {
    var foreign = svg("foreignObject", {
      x: G.leftMargin, y: TOOLBAR_Y_PLACEHOLDER, width: G.plotWidth, height: TOOLBAR_HEIGHT_PLACEHOLDER
    });
    var box = xhtml("div", {
      style: "display:flex;flex-direction:column;gap:5px;" +
             "font:12px system-ui,-apple-system,Segoe UI,sans-serif;color:#333;"
    });
    var row = xhtml("div", {style: "display:flex;gap:8px;align-items:center;"});

    searchInput = xhtml("input", {
      type: "search",
      placeholder: "搜索函数名（回车定位）",
      style: "width:300px;padding:3px 6px;border:1px solid #bbb;border-radius:4px;" +
             "font:12px ui-monospace,Menlo,monospace;"
    });
    var up = xhtml("button", {type: "button", style: BTN, title: "返回上一级"});
    up.textContent = "返回上级";
    var reset = xhtml("button", {type: "button", style: BTN, title: "回到整张图"});
    reset.textContent = "重置";
    matchEl = xhtml("span", {style: "color:#c0392b;font-weight:600;"});

    row.appendChild(searchInput);
    row.appendChild(up);
    row.appendChild(reset);
    row.appendChild(matchEl);

    statusEl = xhtml("div", {
      style: "color:#444;line-height:1.35;word-break:break-all;display:-webkit-box;" +
             "-webkit-line-clamp:3;-webkit-box-orient:vertical;overflow:hidden;"
    });
    statusEl.textContent = pathLabel();

    box.appendChild(row);
    box.appendChild(statusEl);
    foreign.appendChild(box);
    uiGroup.appendChild(foreign);

    searchInput.addEventListener("input", function () {
      query = searchInput.value.trim();
      render();
    });
    searchInput.addEventListener("keydown", function (event) {
      if (event.key === "Enter") locateMatches();
    });
    up.addEventListener("click", zoomUp);
    reset.addEventListener("click", resetView);
  }

  buildToolbar();
  render();
})();
""".replace("TOOLBAR_Y_PLACEHOLDER", str(TOOLBAR_Y)).replace(
    "TOOLBAR_HEIGHT_PLACEHOLDER", str(TOOLBAR_HEIGHT)
)


def parse_folded(path):
    samples = []
    total = 0
    with open(path, "r", encoding="utf-8") as stream:
        for line in stream:
            line = line.rstrip("\n")
            if not line.strip():
                continue
            try:
                stack, count = line.rsplit(" ", 1)
                count = int(count)
            except ValueError:
                continue
            if count <= 0:
                continue
            frames = stack.split(";") if stack else []
            samples.append((frames, count))
            total += count
    return samples, total


def build_tree(samples):
    root = {"name": "", "value": 0, "children": {}}
    for frames, count in samples:
        node = root
        node["value"] += count
        for name in frames:
            child = node["children"].get(name)
            if child is None:
                child = {"name": name, "value": 0, "children": {}}
                node["children"][name] = child
            child["value"] += count
            node = child
    return root


def module_lookup(binary):
    """建立「模块文件名 → 磁盘路径」映射，供 addr2line 使用。"""
    mapping = {}
    if binary:
        mapping[os.path.basename(binary)] = binary

    ldconfig = shutil.which("ldconfig")
    if ldconfig:
        try:
            output = subprocess.run(
                [ldconfig, "-p"], capture_output=True, text=True, check=False
            ).stdout
        except OSError:
            output = ""
        for line in output.splitlines():
            match = re.match(r"\s*(\S+)\s+\(.*\)\s+=>\s+(\S+)\s*$", line)
            if match:
                mapping.setdefault(match.group(1), match.group(2))

    for directory in ("/usr/lib", "/usr/lib64", "/lib", "/lib64", "/usr/local/lib"):
        if not os.path.isdir(directory):
            continue
        for entry in os.listdir(directory):
            path = os.path.join(directory, entry)
            if os.path.isfile(path):
                mapping.setdefault(entry, path)
    return mapping


def walk_nodes(node):
    yield node
    for child in node["children"].values():
        yield from walk_nodes(child)


def merge_into(target, source):
    target["value"] += source["value"]
    for name, child in source["children"].items():
        if name in target["children"]:
            merge_into(target["children"][name], child)
        else:
            target["children"][name] = child


def rename_and_merge(node, mapping):
    children = {}
    for child in node["children"].values():
        renamed = rename_and_merge(child, mapping)
        renamed["name"] = mapping.get(child["name"], child["name"])
        if renamed["name"] in children:
            merge_into(children[renamed["name"]], renamed)
        else:
            children[renamed["name"]] = renamed
    return {"name": node["name"], "value": node["value"], "children": children}


def build_id_of(path):
    """读取 ELF 的 GNU build-id，用于定位独立调试文件。"""
    readelf = shutil.which("readelf")
    if not readelf:
        return None
    try:
        output = subprocess.run(
            [readelf, "-n", path], capture_output=True, text=True, check=False
        ).stdout
    except OSError:
        return None
    match = re.search(r"Build ID:\s*([0-9a-fA-F]+)", output)
    return match.group(1).lower() if match else None


def is_complete_elf(path):
    """调试文件被截断时 addr2line 会报 'file format not recognized'，先校验。"""
    try:
        with open(path, "rb") as stream:
            header = stream.read(64)
            if len(header) < 64 or header[:4] != b"\x7fELF":
                return False
            if header[4] != 2:  # 只对 ELF64 做完整性校验
                return True
            section_offset = int.from_bytes(header[0x28:0x30], "little")
            entry_size = int.from_bytes(header[0x3A:0x3C], "little")
            count = int.from_bytes(header[0x3C:0x3E], "little")
            if section_offset == 0:
                return True
            return section_offset + entry_size * count <= os.path.getsize(path)
    except OSError:
        return False


def debug_file_for(module_path):
    """按 build-id 查找已就绪的独立调试文件（用户缓存优先，其次系统路径）。"""
    build_id = build_id_of(module_path)
    if not build_id:
        return None
    candidates = [
        os.path.join(DEBUG_CACHE, build_id + ".debug"),
        "/usr/lib/debug/.build-id/{}/{}.debug".format(build_id[:2], build_id[2:]),
        "/usr/lib/debug{}.debug".format(module_path),
    ]
    for candidate in candidates:
        if os.path.isfile(candidate) and is_complete_elf(candidate):
            return candidate
    return None


def fetch_debug(module_path, timeout=120):
    """从 DEBUGINFOD_URLS 下载调试文件到用户缓存；失败返回 None。"""
    build_id = build_id_of(module_path)
    if not build_id:
        return None
    destination = os.path.join(DEBUG_CACHE, build_id + ".debug")
    if os.path.isfile(destination) and is_complete_elf(destination):
        return destination

    servers = (os.environ.get("DEBUGINFOD_URLS") or "https://debuginfod.archlinux.org").split()
    for server in servers:
        url = "{}/buildid/{}/debuginfo".format(server.rstrip("/"), build_id)
        try:
            request = urllib.request.Request(
                url, headers={"Accept-Encoding": "gzip", "User-Agent": "ylog-flamegraph"}
            )
            with urllib.request.urlopen(request, timeout=timeout) as response:
                data = response.read()
                if response.headers.get("Content-Encoding") == "gzip" or data[:2] == b"\x1f\x8b":
                    data = gzip.decompress(data)
        except (OSError, urllib.error.URLError, gzip.BadGzipFile):
            continue
        if len(data) < 64 or data[:4] != b"\x7fELF":
            continue
        os.makedirs(DEBUG_CACHE, exist_ok=True)
        partial = destination + ".part"
        with open(partial, "wb") as stream:
            stream.write(data)
        if is_complete_elf(partial):
            os.replace(partial, destination)
            return destination
        os.remove(partial)
    return None


def resolve_names(root, binary, fetch=False):
    """把 [模块 + 0x偏移] 解析成函数名；解析不到的保持原样。"""
    addr2line = shutil.which("addr2line")
    if not addr2line:
        return root

    modules = {}
    for node in walk_nodes(root):
        match = UNRESOLVED.match(node["name"])
        if match:
            modules.setdefault(match.group("module"), set()).add(int(match.group("offset"), 16))
    if not modules:
        return root

    # 只有叶子帧是被采样到的 PC，最近的符号才有参考意义；中间帧的返回地址
    # 常落在别的函数里，宁可保留偏移也不猜。
    leaf_names = {
        node["name"]
        for node in walk_nodes(root)
        if not node["children"] and node["value"] > 0
    }

    paths = module_lookup(binary)
    resolved = {}
    for module, offsets in modules.items():
        path = paths.get(module)
        if not path or not os.path.exists(path):
            continue
        # 有独立调试文件时优先用它：位置信息可信，中间帧也能直接实名。
        source = debug_file_for(path)
        if source is None and fetch:
            source = fetch_debug(path)
        if source is None:
            source = path
        requested = sorted(offsets)
        try:
            output = subprocess.run(
                [addr2line, "-f", "-C", "-e", source] + [hex(offset) for offset in requested],
                capture_output=True,
                text=True,
                check=False,
            ).stdout
        except OSError:
            continue
        lines = output.splitlines()
        names = lines[0::2]
        locations = lines[1::2]
        ranges = symbol_ranges(source)

        for index, offset in enumerate(requested):
            name = names[index].strip() if index < len(names) else ""
            location = locations[index].strip() if index < len(locations) else ""
            if not name or name == "??":
                continue
            # 有调试行，或地址落在符号的 size 区间内：可信实名。
            # 无调试信息时 addr2line 的位置是 "??:?" / "??:0"，不能当实名依据。
            if location and not location.startswith("??"):
                trusted = True
            else:
                trusted = in_symbol_range(ranges, offset)
            if trusted:
                resolved["[{} + 0x{:x}]".format(module, offset)] = name
            elif "[{} + 0x{:x}]".format(module, offset) in leaf_names and near_symbol_start(
                ranges, offset
            ):
                # 无调试信息、地址略超出已导出符号的 size：给出近似名。
                resolved["[{} + 0x{:x}]".format(module, offset)] = "~" + name

    if resolved:
        root = rename_and_merge(root, resolved)
    return root


def symbol_ranges(path):
    """返回按地址排序的 (起始地址, 长度) 列表；优先完整 .symtab，退化到 .dynsym。"""
    for args in (
        ["nm", "-S", "--defined-only", path],
        ["nm", "-D", "-S", "--defined-only", path],
    ):
        try:
            output = subprocess.run(args, capture_output=True, text=True, check=False).stdout
        except OSError:
            continue
        ranges = []
        for line in output.splitlines():
            fields = line.split(None, 3)
            if len(fields) < 4:
                continue
            kind = fields[2]
            if kind not in ("t", "T", "w", "W", "i", "I"):
                continue
            try:
                address = int(fields[0], 16)
                size = int(fields[1], 16)
            except ValueError:
                continue
            ranges.append((address, size))
        if ranges:
            ranges.sort()
            return ranges
    return []


def in_symbol_range(ranges, offset):
    addresses = [address for address, _ in ranges]
    index = bisect.bisect_right(addresses, offset) - 1
    if index < 0:
        return False
    address, size = ranges[index]
    return size > 0 and address <= offset < address + size


def near_symbol_start(ranges, offset):
    addresses = [address for address, _ in ranges]
    index = bisect.bisect_right(addresses, offset) - 1
    if index < 0:
        return False
    address, _ = ranges[index]
    return 0 <= offset - address <= GUESS_WINDOW


def normalize(node):
    children = sorted(node["children"].values(), key=lambda c: (-c["value"], c["name"]))
    return {
        "name": node["name"],
        "value": node["value"],
        "children": [normalize(child) for child in children],
    }


def max_depth(node):
    if not node["children"]:
        return 0
    return 1 + max(max_depth(child) for child in node["children"])


def layout(node, x, width, depth, out):
    for child in node["children"]:
        child_width = width * child["value"] / node["value"]
        out.append((x, depth, child_width, child))
        layout(child, x, child_width, depth + 1, out)
        x += child_width


def color_for(name, palette):
    # FNV-1a：同一帧名每次渲染颜色一致，便于跨次对比。
    digest = 2166136261
    for ch in name:
        digest = ((digest ^ ord(ch)) * 16777619) & 0xFFFFFFFF
    if palette == "hot":
        return "hsl({}, 75%, {}%)".format(10 + digest % 45, 55 + digest % 15)
    return "hsl({}, 60%, 66%)".format(digest % 360)


def truncate(name, width):
    limit = int((width - 6) / 6.6)
    if limit <= 2:
        return ""
    if len(name) <= limit:
        return name
    return name[: max(1, limit - 1)] + "\u2026"


def describe(node, total):
    own = node["value"] - sum(child["value"] for child in node["children"])
    return "{}（自身 {} 样本, 含子树 {} 样本, {:.1f}%）".format(
        node["name"] or "[root]", own, node["value"], 100.0 * node["value"] / total
    )


def collect_self(node, totals):
    own = node["value"] - sum(child["value"] for child in node["children"])
    if node["name"] and own > 0:
        totals[node["name"]] = totals.get(node["name"], 0) + own
    for child in node["children"]:
        collect_self(child, totals)


def top_self(tree, limit):
    totals = {}
    collect_self(tree, totals)
    return sorted(totals.items(), key=lambda item: (-item[1], item[0]))[:limit]


def render_axis(plot_width, graph_bottom):
    parts = []
    for fraction in (0.0, 0.25, 0.5, 0.75, 1.0):
        x = LEFT_MARGIN + fraction * plot_width
        parts.append(
            '<line x1="{:.1f}" y1="{}" x2="{:.1f}" y2="{}" stroke="#e2e2e2"/>'.format(
                x, GRAPH_TOP - 4, x, graph_bottom
            )
        )
        anchor = "start" if fraction == 0.0 else ("end" if fraction == 1.0 else "middle")
        parts.append(
            '<text x="{:.1f}" y="{}" font-size="10" fill="#888" '
            'text-anchor="{}">{:.0f}%</text>'.format(
                x, GRAPH_TOP - 5, anchor, fraction * 100
            )
        )
    return parts


def render_frames(tree, total, rows, plot_width, palette):
    frames = []
    layout(tree, LEFT_MARGIN, plot_width, 0, frames)
    parts = [
        '<g id="fg-frames" transform="translate({}, {})">'.format(LEFT_MARGIN, GRAPH_TOP)
    ]
    for x, depth, frame_width, node in frames:
        if frame_width < 1:
            continue
        # 静态回退用相对坐标：外层 group 已平移到绘图区原点。
        x_rel = x - LEFT_MARGIN
        # 与脚本一致：根贴底，深度越大越靠上。
        y = (rows - 1 - depth) * FRAME_HEIGHT
        parts.append(
            '<g><title>{}</title>'
            '<rect x="{:.2f}" y="{}" width="{:.2f}" height="{}" fill="{}" '
            'stroke="#ffffff" stroke-width="1"/>'.format(
                html.escape(describe(node, total)),
                x_rel,
                y,
                frame_width,
                FRAME_HEIGHT - 1,
                color_for(node["name"], palette),
            )
        )
        label = truncate(node["name"], frame_width)
        if label:
            parts.append(
                '<text x="{:.2f}" y="{}" font-size="11" fill="#1b1b1b">{}</text>'.format(
                    x_rel + 4, y + FRAME_HEIGHT - 6, html.escape(label)
                )
            )
        parts.append("</g>")
    parts.append("</g>")
    return parts


def render_top(top, total, top_y, width, metric):
    parts = [
        '<text x="{}" y="{}" font-size="12" font-weight="bold" fill="#1b1b1b">'
        "Top 自身耗时（flat，{}）</text>".format(LEFT_MARGIN, top_y, html.escape(metric))
    ]
    name_x = LEFT_MARGIN + 92
    self_x = width - RIGHT_MARGIN
    name_width = self_x - name_x - 120
    for rank, (name, own) in enumerate(top, start=1):
        row_y = top_y + rank * TOP_ROW_HEIGHT + 4
        tooltip = "{} · 自身 {} 样本 ({:.1f}%)".format(name, own, 100.0 * own / total)
        parts.append(
            '<text x="{}" y="{}" font-size="11" fill="#888">{}</text>'.format(
                LEFT_MARGIN, row_y, rank
            )
        )
        parts.append(
            '<text x="{}" y="{}" font-size="11" fill="#c0392b">{:.1f}%</text>'.format(
                LEFT_MARGIN + 24, row_y, 100.0 * own / total
            )
        )
        parts.append(
            '<text x="{}" y="{}" font-size="11" fill="#1b1b1b"><title>{}</title>{}</text>'.format(
                name_x,
                row_y,
                html.escape(tooltip),
                html.escape(truncate(name, name_width)),
            )
        )
        parts.append(
            '<text x="{}" y="{}" font-size="11" fill="#555" text-anchor="end">{}</text>'.format(
                self_x, row_y, own
            )
        )
    return parts


def render(tree, total, title, width, palette, top_limit, metric):
    plot_width = width - LEFT_MARGIN - RIGHT_MARGIN

    tree = normalize(tree)
    rows = max_depth(tree) + 1
    graph_bottom = GRAPH_TOP + rows * FRAME_HEIGHT

    top = top_self(tree, top_limit)
    top_y = graph_bottom + 26
    top_bottom = top_y + 18 + len(top) * TOP_ROW_HEIGHT
    height = top_bottom + 12

    parts = []
    parts.append(
        '<svg xmlns="http://www.w3.org/2000/svg" width="{0}" height="{1}" '
        'viewBox="0 0 {0} {1}" font-family="ui-monospace, SFMono-Regular, Menlo, monospace">'.format(
            width, height
        )
    )
    parts.append('<rect width="100%" height="100%" fill="#f7f7f7"/>')
    parts.append(
        '<text x="{0}" y="22" font-size="15" font-weight="bold" fill="#1b1b1b">{1}</text>'.format(
            LEFT_MARGIN, html.escape(title)
        )
    )
    parts.append(
        '<text x="{0}" y="38" font-size="11" fill="#555">{1:,} 个样本 · '
        "宽度 = 当前视图内{2}占比；悬停看完整函数名，点击下钻，搜索回车定位</text>".format(
            LEFT_MARGIN, total, html.escape(metric)
        )
    )

    parts.append('<g id="fg-ui"></g>')
    parts.extend(render_axis(plot_width, graph_bottom))
    parts.extend(render_frames(tree, total, rows, plot_width, palette))
    parts.extend(render_top(top, total, top_y, width, metric))

    payload = {
        "total": total,
        "tree": tree,
        "geom": {
            "plotWidth": plot_width,
            "frameHeight": FRAME_HEIGHT,
            "graphTop": GRAPH_TOP,
            "rows": rows,
            "leftMargin": LEFT_MARGIN,
            "width": width,
            "height": height,
            "palette": palette,
        },
    }
    data_json = json.dumps(payload, ensure_ascii=False)
    # 作为 XML 文本嵌入：转义 & 与 <；JSON 解析会把 \u003c 还原成 '<'。
    data_json = data_json.replace("&", "&amp;").replace("<", "\\u003c")
    parts.append(
        '<script type="application/json" id="fg-data">{}</script>'.format(data_json)
    )
    parts.append('<script type="text/javascript"><![CDATA[\n' + SCRIPT + "\n]]></script>")
    parts.append("</svg>")
    return "\n".join(parts) + "\n"


def main(argv):
    parser = argparse.ArgumentParser(description="把折叠栈渲染为交互式 SVG 火焰图")
    parser.add_argument("folded", help="bench_profile 产出的折叠栈文件")
    parser.add_argument("svg", help="输出 SVG 路径")
    parser.add_argument("--title", default="Ylog 性能耗时分布", help="图标题")
    parser.add_argument("--width", type=int, default=1400, help="SVG 宽度（像素）")
    parser.add_argument("--binary", default=None, help="被测程序路径，用于解析其内部符号")
    parser.add_argument("--palette", choices=("hash", "hot"), default="hash", help="配色方案")
    parser.add_argument("--top", type=int, default=15, help="Top 自身耗时列出的条数")
    parser.add_argument(
        "--metric", default="CPU 样本", help="图注里的样本口径，如 CPU 样本 / 墙钟样本"
    )
    parser.add_argument(
        "--no-resolve", action="store_true", help="不调用 addr2line 解析未知符号"
    )
    parser.add_argument(
        "--fetch-debug",
        action="store_true",
        help="缺失调试文件时按 build-id 从 DEBUGINFOD_URLS 拉取到用户缓存",
    )
    args = parser.parse_args(argv)

    samples, total = parse_folded(args.folded)
    if total == 0:
        print("错误: 折叠栈为空，没有可渲染的样本", file=sys.stderr)
        return 2

    tree = build_tree(samples)
    if not args.no_resolve:
        tree = resolve_names(tree, args.binary, args.fetch_debug)

    document = render(
        tree, total, args.title, args.width, args.palette, args.top, args.metric
    )
    with open(args.svg, "w", encoding="utf-8") as stream:
        stream.write(document)
    print("火焰图已写入: {}（{} 个样本，交互式）".format(args.svg, total))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

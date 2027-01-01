"""Make a local offline index from capture directories under WORK/shots."""
from pathlib import Path
import json
import sys
from river import WORK, HERE

def gallery(paths):
    rows = []
    for arg in paths:
        folder = Path(arg).resolve()
        if folder.parent != (WORK/"shots").resolve() or not (folder/"index.html").is_file():
            raise ValueError("Expected an existing capture directory under shots")
        record=json.loads((folder/"capture.json").read_text(encoding="utf8"))
        cfg=record["scene"]
        labels={"portraits":"三张静态人像","face":"三维人脸" if cfg["sss"] else "关闭皮肤散射",
                "valley":"山谷平移" if cfg["pan"] else "山谷","rapids":"河水"}
        title=labels[cfg["shot"]]
        if record["options"]["ui"]:
            title+="与 HUD"
        rows.append([title,"shots/"+folder.name])
    template=(HERE/"gallery.template.html").read_text(encoding="utf8")
    if rows:
        (WORK/"index.html").write_text(template.replace("__SHOTS__",json.dumps(rows)),encoding="utf8")
        print(WORK/"index.html")

if __name__=="__main__":
    gallery(sys.argv[1:])

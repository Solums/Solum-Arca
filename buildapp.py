#!/usr/bin/env python3
import json
import os
import sys
import sqlite3

def main():
    # 切换到脚本所在目录
    os.chdir(os.path.dirname(os.path.abspath(__file__)))

    # 1. 读取 Info.json
    if not os.path.isfile("Info.json"):
        sys.exit("错误：当前目录缺少 Info.json")
    with open("Info.json", "r", encoding="utf-8") as f:
        try:
            info = json.load(f)
        except json.JSONDecodeError as e:
            sys.exit(f"错误：Info.json 格式无效 - {e}")

    app_name = info.get("appName")
    version = info.get("version", "1.0.0")
    platforms = info.get("platforms", {})

    if not app_name:
        sys.exit("错误：Info.json 中必须包含 'appName'")
    if not platforms:
        sys.exit("错误：Info.json 中必须包含 'platforms'")

    app_file = f"{app_name}.app"
    print(f"应用名: {app_name}")
    print(f"版本:   {version}")
    print(f"平台入口: {list(platforms.keys())}")

    # 2. 创建数据库
    if os.path.exists(app_file):
        try:
            os.remove(app_file)
            print(f"已删除旧文件 {app_file}")
        except PermissionError as e:
            sys.exit(f"无法删除 {app_file}，请关闭占用它的程序后重试。")

    conn = sqlite3.connect(app_file)
    c = conn.cursor()
    c.execute("PRAGMA journal_mode=WAL")
    c.execute("CREATE TABLE meta (key TEXT PRIMARY KEY, value TEXT)")
    c.execute("CREATE TABLE binaries (path TEXT PRIMARY KEY, executable INTEGER DEFAULT 0, content BLOB)")
    c.execute("CREATE TABLE user_data (path TEXT PRIMARY KEY, content BLOB)")

    # 3. 写入元数据
    c.execute("INSERT INTO meta VALUES ('appName', ?)", (app_name,))
    c.execute("INSERT INTO meta VALUES ('version', ?)", (version,))
    for plat_key, entry_path in platforms.items():
        # entry:{arch}/{os} -> 相对路径（例如 bin/myapp.exe）
        c.execute("INSERT OR REPLACE INTO meta VALUES (?, ?)",
                  (f"entry:{plat_key}", entry_path.replace("\\", "/")))
    conn.commit()

    # 4. 扫描 Binary 目录
    binary_dir = "Binary"
    if not os.path.isdir(binary_dir):
        conn.close()
        sys.exit("错误：缺少 Binary 目录")

    total = 0
    for arch in os.listdir(binary_dir):
        arch_path = os.path.join(binary_dir, arch)
        if not os.path.isdir(arch_path):
            continue
        for os_name in os.listdir(arch_path):
            plat_path = os.path.join(arch_path, os_name)
            if not os.path.isdir(plat_path):
                continue

            plat_key = f"{arch}/{os_name}"
            entry_rel = platforms.get(plat_key, "").replace("\\", "/")

            for root, dirs, files in os.walk(plat_path):
                for file in files:
                    full = os.path.join(root, file)
                    # 相对于平台根目录的路径
                    rel = os.path.relpath(full, plat_path).replace("\\", "/")
                    # 数据库中存储的路径
                    db_path = f"Binary/{arch}/{os_name}/{rel}"

                    with open(full, "rb") as bf:
                        content = bf.read()

                    is_exec = 1 if rel == entry_rel else 0
                    c.execute("INSERT INTO binaries(path, executable, content) VALUES (?, ?, ?)",
                              (db_path, is_exec, content))
                    total += 1

    conn.commit()
    print(f"打包二进制文件: {total} 个")

    # 5. 扫描 Data 目录
    data_dir = "Data"
    if os.path.isdir(data_dir):
        data_count = 0
        for root, dirs, files in os.walk(data_dir):
            for file in files:
                full = os.path.join(root, file)
                rel = os.path.relpath(full, data_dir).replace("\\", "/")
                with open(full, "rb") as bf:
                    content = bf.read()
                c.execute("INSERT INTO user_data(path, content) VALUES (?, ?)",
                          (rel, content))
                data_count += 1
        conn.commit()
        print(f"打包初始数据: {data_count} 个文件")
    else:
        print("Data 目录不存在，跳过初始数据")

    conn.close()
    print(f"\n✅ 打包完成: {app_file}")

if __name__ == "__main__":
    main()
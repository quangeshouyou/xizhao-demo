# -*- coding: utf-8 -*-
"""export_defense.py - 用 PowerPoint COM 打开 defense.pptx，导出 PDF 与逐页 PNG 预览。

运行：python export_defense.py
输出：../defense.pdf、../_preview/slide_XX.png
"""
import os
import pythoncom
import win32com.client

HERE = os.path.dirname(os.path.abspath(__file__))
PRES = os.path.dirname(HERE)
PPTX = os.path.join(PRES, 'defense.pptx')
PDF = os.path.join(PRES, 'defense.pdf')
PREVIEW = os.path.join(PRES, '_preview')


def pick():
    for prog in ('PowerPoint.Application', 'KWPP.Application'):
        try:
            app = win32com.client.Dispatch(prog)
            return prog, app
        except Exception as e:
            print('dispatch fail', prog, repr(e))
    raise SystemExit('no PowerPoint/WPS COM')


def main():
    os.makedirs(PREVIEW, exist_ok=True)
    pythoncom.CoInitialize()
    prog, app = pick()
    print('using', prog, 'version', getattr(app, 'Version', '?'))
    try:
        app.Visible = False
    except Exception:
        pass
    pres = app.Presentations.Open(os.path.abspath(PPTX), WithWindow=False)
    n = pres.Slides.Count
    print('slides', n)
    if os.path.exists(PDF):
        try:
            os.remove(PDF)
        except Exception:
            pass
    ok = False
    try:
        pres.ExportAsFixedFormat(os.path.abspath(PDF), 2)
        ok = os.path.exists(PDF)
        print('ExportAsFixedFormat', ok)
    except Exception as e:
        print('ExportAsFixedFormat err', repr(e))
    if not ok:
        try:
            pres.SaveAs(os.path.abspath(PDF), 32)
            ok = os.path.exists(PDF)
            print('SaveAs32', ok)
        except Exception as e:
            print('SaveAs32 err', repr(e))
    for f in os.listdir(PREVIEW):
        if f.startswith('slide_') and f.endswith('.png'):
            os.remove(os.path.join(PREVIEW, f))
    for i in range(1, n + 1):
        out = os.path.join(os.path.abspath(PREVIEW), f'slide_{i:02d}.png')
        try:
            pres.Slides(i).Export(out, 'PNG', 1920, 1080)
        except Exception as e:
            print('slide export err', i, repr(e))
    pres.Close()
    try:
        app.Quit()
    except Exception:
        pass
    print('pdf', os.path.getsize(PDF) if os.path.exists(PDF) else None)
    print('pngs', len([f for f in os.listdir(PREVIEW) if f.startswith('slide_')]))


if __name__ == '__main__':
    main()

@echo off
rem 本番機で petad の候補の全量検証を走らせる。採掘を止めて、空きメモリが 12GB 以上あるときに使う。
rem 先に環境変数 YOSC（upstream\YaneuraOu と runtime を持つフォルダー）を設定する。Python の場所は PY で替えられる。
rem 本番の GUI・常駐 petad・runtime\petad には触らない。結果は C:\petad_work\<日時>\report.md。
cd /d "%~dp0.."
if not defined PY set PY=py
"%PY%" scripts\validate_on_shogi.py %*
echo.
pause

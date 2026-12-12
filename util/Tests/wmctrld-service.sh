#!/bin/sh
command -v python3 >/dev/null 2>&1 || exit 77
exec python3 "${srcdir:-.}/wmctrld-service.py"

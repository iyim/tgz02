#!/system/bin/sh
F=/data/local/tmp/t9_ui/status.public.json
echo "=== keys in status.public.json ==="
grep -o '"[a-z_]*":' "$F" 2>/dev/null | sort -u | tr '\n' ' '
echo
echo "=== dialog block ==="
grep -o '"dialog":{[^}]*}' "$F" 2>/dev/null
echo
echo "=== route block (if any) ==="
grep -o '"route[a-z_]*":[^,}]*' "$F" 2>/dev/null | head -5

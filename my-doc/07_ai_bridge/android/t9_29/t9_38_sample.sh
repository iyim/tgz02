#!/system/bin/sh
# T9-38: sample the worker's public dialog state once a second (what the resume watchdog sees).
N=${1:-20}
S=/data/local/tmp/t9_ui/status.public.json
i=0
while [ $i -lt $N ]; do
    ST=$(sed -n 's/.*"dialog":{"state":"\([a-z]*\)".*/\1/p' $S 2>/dev/null)
    LS=$(sed -n 's/.*"listening":\([0-9]*\).*/\1/p' $S 2>/dev/null)
    echo "$(date '+%H:%M:%S') state=${ST:-?} listening=${LS:-?}"
    i=$((i+1))
    sleep 1
done

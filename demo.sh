#!/usr/bin/bash
# demo.sh - smon 5분 시연 진행 (오른쪽 터미널에서 실행, 왼쪽에는 ./smon)
#
# 엔터를 누를 때마다 다음 장면으로 넘어간다. 각 장면은 스스로 끝나는 프로그램만 쓴다.

cd "$(dirname "$0")" || exit 1

step() {
    echo
    echo "=================================================="
    echo " $1"
    echo "=================================================="
    echo " 왼쪽에서 볼 것: $2"
    printf " [엔터] 실행 "
    read -r _
}

cleanup() {
    # 중간에 Ctrl+C로 끝내도 시연 프로세스를 남기지 않는다 (hog -i는 SIGTERM을 무시하므로 KILL)
    pkill -KILL -U "$(id -u)" -x hog 2>/dev/null
    pkill -U "$(id -u)" -x memhog 2>/dev/null
    pkill -U "$(id -u)" -x load 2>/dev/null
    pkill -U "$(id -u)" -x z 2>/dev/null
}
trap 'cleanup; echo; echo "시연 중단: 정리 완료"; exit 1' INT TERM

echo "smon 시연 - 왼쪽 창에서 ./smon 을 먼저 띄워 두세요."

step "1. CPU 부하: 자식 4개가 코어 4개를 10초 동안 사용" \
     "코어 막대 4개가 100%, 전체 CPU 약 50%, load 4개가 목록 맨 위"
./load 4 10

step "2. 메모리: 500MB를 20초 동안 사용" \
     "MEM 막대가 오르고 목록에 memhog 500M"
./memhog 500 20 &
sleep 21
wait

step "3. 네트워크: 노트북 cmd에서 아래 명령 실행 (서버가 100MB를 보냄)" \
     "NET net0 보냄 속도가 MB/s 단위로 오름"
echo '   ssh comunix "dd if=/dev/zero bs=1024k count=100" > NUL'
printf " 노트북에서 실행이 끝나면 [엔터] "
read -r _

step "4. 좀비: 부모가 회수하지 않는 자식 만들기" \
     "Z <defunct> 등장 -> 왼쪽에서 z, y 누르면 사라짐"
./z &
echo " 좀비 생성됨. 왼쪽 창에서 z -> y 를 눌러 정리하세요."
printf " 정리를 확인했으면 [엔터] "
read -r _

step "5. CPU 폭주: SIGTERM을 무시하는 무한 루프 실행" \
     "hog 100% -> 10초 뒤 'CPU 폭주' -> x, y: 'SIGTERM 무시' 표시 -> 다시 x, y: SIGKILL로 사라짐"
./hog -i &
echo " hog 실행됨. 10초 기다린 뒤 왼쪽 창에서 x -> y 를 누르세요."
echo " 'SIGTERM 무시' 표시가 뜨면 다시 x -> y 를 눌러 SIGKILL로 정리하세요."
printf " 정리를 확인했으면 [엔터] "
read -r _

step "6. 마무리" \
     "왼쪽 창 크기를 줄여 목록이 맞춰지는 것 확인 -> Ctrl+C로 smon 종료"
cleanup
echo " 남은 시연 프로세스:"
ps -U "$(id -u)" -o pid,s,comm | egrep "hog|memhog|load|defunct| z$" || echo "   없음"
echo
echo "시연 끝"

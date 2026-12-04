# smon

Solaris 실습 서버 상태 모니터입니다. 서버의 CPU·메모리·디스크·네트워크와 모든 사용자의 프로세스를 터미널에 2초마다 그립니다.
실습하다 남긴 좀비와 무한 루프 프로세스를 찾아 키 하나로 정리합니다. 정리는 항상 "표시 → 확인(y) → 시그널" 순서로, 내 프로세스에만 일어납니다. `SIGTERM`을 무시하고 버티는 프로세스는 표시해 두었다가 다음 정리 때 `SIGKILL`로 끝냅니다.

[![License: MIT](https://img.shields.io/badge/license-MIT-blue)](LICENSE)
[![C](https://img.shields.io/badge/C-gnu99-A8B9CC?logo=c&logoColor=white)](smon.c)
[![Solaris](https://img.shields.io/badge/SunOS-5.11%20(Solaris%2011.3)-F80000?logo=oracle&logoColor=white)](#실행-환경)
[![GCC](https://img.shields.io/badge/GCC-4.8.2-FFCC00?logo=gnu&logoColor=black)](Makefile)
[![kstat](https://img.shields.io/badge/kstat-libkstat-555555)](smon.c)

![smon architecture](docs/images/architecture.svg)

서울과학기술대학교 컴퓨터공학과 유닉스프로그래밍(2026-2) 기말 프로젝트입니다. 학교 실습 서버 `comunix`에서 만들고 시험했습니다.

## 들어 있는 것

| 파일 | 무엇 | 쓰는 것 |
| --- | --- | --- |
| [`smon.c`](smon.c) | 상태 모니터. 전체·코어별 CPU와 클럭, 부하, 메모리, 홈 디스크, 네트워크 송수신 속도, 로그인 수, 모든 사용자의 프로세스(사용자·CPU%·메모리). 좀비와 CPU 폭주(80% 이상 10초)를 맨 위로 올리고 표시합니다. `z`·`x` 키로 정리합니다 | `/proc/<pid>/psinfo`, `kstat`, `getloadavg`, `sysconf`, `statvfs`, `getutxent`, `getpwuid`, `sigaction`, `sigprocmask`, `setitimer`, `raise`, `termios`, `setvbuf`, `kill` |
| [`load.c`](load.c) | 시연용 CPU 부하. 자식 N개(최대 4)가 코어 하나씩을 쓰고 `alarm`으로 스스로 끝납니다. 부모가 모두 회수하고 종료 원인과 자식들이 쓴 CPU 시간 합계를 출력합니다 | `fork`, `alarm`, `wait`, `WIFSIGNALED`, `getrusage` |
| [`memhog.c`](memhog.c) | 시연용 메모리 사용. 지정한 MB(최대 1024)의 모든 페이지에 값을 써서 실제 사용량에 잡히게 합니다 | `malloc`, `memset`, `sleep` |
| [`hog.c`](hog.c) | 시연용 무한 루프. 60초 뒤 스스로 끝납니다. `-i`를 주면 `SIGTERM`을 무시합니다 | `alarm`, `signal` |
| [`z.c`](z.c) | 시연용 좀비. 부모가 60초 동안 자식을 회수하지 않습니다 | `fork` |
| [`demo.sh`](demo.sh) | 5분 시연 진행. 엔터마다 다음 장면으로 넘어가고, 중단하면 시연 프로세스를 정리합니다 | bash |
| [`Makefile`](Makefile) | 전부 빌드 | make |

## 빠른 시작

1. **빌드**: 서버에서 저장소를 받아 `make`를 실행합니다.
   ```sh
   make
   ```
2. **실행**: 2초마다 갱신하는 상태판을 띄웁니다. `./smon -1`은 한 번만 출력하고 끝납니다.
   ```sh
   ./smon
   ```
3. **조작**: 화면 아래 안내대로 키를 누릅니다.

   | 키 | 동작 |
   | --- | --- |
   | `q`, Ctrl+C | 종료 (터미널 설정 복구) |
   | `r` | 즉시 갱신 |
   | `z` → `y` | 내 좀비의 부모에게 `SIGTERM` |
   | `x` → `y` | 내 CPU 폭주 프로세스에 `SIGTERM` |
   | 다시 `z`·`x` → `y` | `SIGTERM`을 무시한 프로세스에 `SIGKILL` |
   | Ctrl+Z, `fg` | 잠시 멈췄다가 이어서 실행 (터미널 설정 복구 후 다시 설정) |

   `y`를 누르기 전에 확인 문구에 대상의 PID와 이름이 나옵니다.

4. **시연**: 창을 둘 띄워 왼쪽에서 `./smon`, 오른쪽에서 `bash demo.sh`를 실행하고 엔터로 장면을 넘깁니다. CPU 부하 → 메모리 → 네트워크 → 좀비 정리 → 폭주 정리(`SIGTERM` 무시 → `SIGKILL`) → 종료 순서입니다.

## 어떻게 동작하나

- **읽기**: Solaris의 `/proc`는 텍스트가 아니라 구조체입니다. `/proc/<pid>/psinfo`를 `read` 한 번으로 `psinfo_t`째 읽어 PID·부모·사용자·누적 CPU 시간·메모리를 얻습니다. CPU와 네트워크는 `kstat`(`cpu_stat`, `cpu_info`, `link`)에서 읽습니다.
- **계산**: 커널 값은 모두 누적값이라 직전 측정과의 차이를 흐른 시간으로 나눕니다. Solaris가 주는 `pr_pctcpu`는 감쇠 평균이라 천천히 올라가서 쓰지 않습니다.
- **판정**: 좀비는 실행 단위가 없는 프로세스(`pr_nlwp == 0`)입니다. 폭주는 CPU 80% 이상이 10초 넘게 이어진 프로세스입니다. pid는 재사용되므로 시작 시각(`pr_start`)까지 같아야 같은 프로세스로 봅니다.
- **갱신**: `setitimer(ITIMER_REAL)`가 2초마다 `SIGALRM`을 보냅니다. 핸들러는 `SA_RESTART` 없이 등록해 키 입력을 기다리는 `read`가 `EINTR`로 깨어나게 하고, 플래그만 세웁니다. 측정·그리기는 메인 루프가 합니다.
- **시그널 막기**: `SIGALRM`·`SIGINT`·`SIGWINCH`·`SIGTSTP` 등은 평소 `sigprocmask`로 막아 두고 `read`로 기다리는 동안에만 받습니다. 그래서 측정·그리기 도중의 `write`가 끊기지 않고, 출력이 잠시 막혀도(느린 접속, Ctrl+S) 갱신이 멈추지 않습니다.
- **정리**: `y`를 누르면 확인 문구에 보여 준 대상 가운데 지금도 조건에 맞고 `/proc`에서 다시 읽은 시작 시각이 같은 프로세스에만 `kill`을 보냅니다. 0.5초 뒤 다시 재서 결과를 알려 주고, `SIGTERM`을 받고도 살아 있으면 표시해 두었다가 다음 정리 때 잡을 수도 무시할 수도 없는 `SIGKILL`을 보냅니다.
- **화면**: `setvbuf`로 stdout을 완전 버퍼링해 한 화면을 `write` 한 번으로 내보내므로 깜빡이지 않습니다. 자동 줄바꿈을 꺼서 창보다 긴 줄은 잘리고 화면이 밀리지 않습니다.
- **터미널**: `termios`로 한 글자씩 입력받고, `SIGWINCH`로 창 크기를 따라가며, 종료할 때 원래 설정을 복구합니다. Ctrl+Z(`SIGTSTP`)를 받으면 설정을 복구한 뒤 `raise(SIGTSTP)`로 실제로 멈추고, `fg`로 이어지면 다시 설정합니다.

## 지키는 것

- 다른 사용자의 프로세스는 보여 주기만 합니다. 정리는 내 프로세스에만 합니다.
- smon 자신과 그 조상(셸, sshd)은 정리 대상에서 빠집니다. 화면에 `@`로 표시합니다.
- 좀비는 직접 죽일 수 없으므로 부모에게 시그널을 보냅니다. 부모가 내 셸이면 접속이 끊기므로 정리하지 않고 알려 줍니다.
- 정리는 확인(`y`)을 받은 뒤에만, 확인 문구에 보여 준 프로세스에만 합니다. 그사이 끝났거나 조건이 바뀐 것은 건너뜁니다.
- `SIGKILL`은 `SIGTERM`을 무시한 것이 확인된 프로세스에만, 다시 확인을 받은 뒤 보냅니다.
- 공용 서버이므로 시연 프로그램은 모두 크기와 시간에 상한이 있고 스스로 끝납니다.

## 실행 환경

| 항목 | 값 |
| --- | --- |
| OS | SunOS 5.11 (Solaris 11.3), x86 64비트 |
| 컴파일러 | GCC 4.8.2, `-std=gnu99` |
| 라이브러리 | `libkstat` (Solaris 기본) |

`/proc` 구조체와 `kstat`은 Solaris 전용이라 Linux에서는 빌드되지 않습니다. 온도는 이 서버가 일반 사용자에게 센서를 열어 두지 않아 표시하지 않습니다.

## 개발

```sh
make          # smon, load, memhog, hog, z 빌드
make clean    # 실행 파일 지우기
./smon -1     # 한 번 출력으로 동작 확인
```

```
.
├── smon.c        상태 모니터
├── load.c        시연: CPU 부하 (fork + alarm + wait)
├── memhog.c      시연: 메모리 사용
├── hog.c         시연: 무한 루프
├── z.c           시연: 좀비
├── demo.sh       5분 시연 진행
├── Makefile
└── docs/images/  구조 그림
```

## License

[MIT](LICENSE)

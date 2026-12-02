# Devez Capture

윈도우용 C++·Win32 캡처 도구입니다. Windows 10 2004 이상과 Windows 11에서 실행하면 작업 표시줄의 알림 영역에서 대기합니다.

첫 실행에서 현재 사용자에 대해 Windows 로그인 자동 시작을 등록합니다. Windows의 시작 앱 설정에서 자동 시작을 관리할 수 있습니다.

| 기본 단축키 | 동작 |
| --- | --- |
| `Ctrl+Shift+F9` | 연결된 모든 모니터의 화면을 캡처합니다. |
| `Ctrl+Shift+F10` | 드래그한 영역을 캡처합니다. |
| `Ctrl+Shift+F11` | 마우스로 클릭한 창을 캡처합니다. |

영역 캡처는 밝은 내부와 2px 점선으로 범위를 표시합니다. 창 캡처는 포인터 아래의 창 테두리를 강조하고 클릭한 창을 캡처합니다. 미리보기에는 최소화·최대화·복원·닫기 버튼이 있으며, 위치와 복원 크기를 다음 실행에도 기억합니다. 처음 열 때는 작업 영역 가로와 세로의 80% 크기입니다.

- 이미지를 왼쪽 클릭하면 다른 주석 위에도 번호 스탬프를 찍습니다. 새 캡처마다 1부터 시작하며, 스탬프를 가리킨 상태에서 휠로 크기를 조절합니다.

- 왼쪽 드래그로 빨간 사각형을 그립니다. 기본 두께는 원본 이미지 기준 2px이며, 드래그 중이나 사각형을 선택한 뒤 휠로 조절합니다.

- 오른쪽 클릭이나 드래그로 Pretendard 텍스트를 입력합니다. 클릭으로 여는 상자는 한 줄 높이로 시작합니다. 상자는 입력 내용에 맞춰 커지며, 적용하면 글자에 맞게 줄어듭니다. `Shift+Enter`로 줄바꿈하고, `Enter`로 적용하며, `Esc`로 취소합니다. 텍스트에 포커스가 있으면 `Ctrl+Z/A/C/X/V`는 텍스트에 적용됩니다.

- 주석에 마우스를 올리면 오른쪽 위에서 삭제하고, 오른쪽 아래를 끌어 크기를 변경하며, 왼쪽 아래를 끌어 이동합니다. 텍스트는 왼쪽 위에서 수정합니다. `Ctrl+Z`로 주석 변경을 되돌립니다. 테두리 두께·글자 크기·스탬프 크기는 다음 실행에도 적용됩니다.

텍스트 입력을 마치고 `Ctrl+C`를 누르면 주석이 포함된 원본 크기 이미지가 복사되고 창이 닫힙니다. Windows 알림에 **편집된 미리보기 복사됨**이 표시됩니다. 트레이의 **도움말**에서 동작과 현재 단축키를 확인하고 **단축키 설정**에서 단축키를 바꿀 수 있습니다.

`Ctrl+S`를 누르면 입력 중인 텍스트를 포함한 현재 편집 내용을 원본 크기 PNG로 저장할 위치를 선택할 수 있습니다.

앱에 포함된 Pretendard 글꼴과 참고한 창 제어 아이콘의 라이선스는 `assets`에 있습니다.

## 빌드

빌드하려면 Visual Studio 2022의 C++ 데스크톱 개발 도구, Windows SDK 10.0.19041 이상, CMake가 필요합니다.

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
.\build\Release\DevezCapture.exe
```

회귀 테스트는 `ctest --test-dir build -C Release --output-on-failure`로 실행합니다. 4K PNG의 원본 픽셀과 여러 모니터 배치·혼합 배율의 좌표 계산을 검증합니다.

전체 화면과 영역은 GDI로 픽셀을 메모리에 복사합니다. 창을 선택한 경우에만 Direct3D를 불러와 Windows Graphics Capture로 해당 창의 한 프레임을 읽습니다. 미리보기는 한 장을 메모리에 유지하고 닫으면 해제합니다. [GDI BitBlt](https://learn.microsoft.com/windows/win32/api/wingdi/nf-wingdi-bitblt), [Windows Graphics Capture 창 캡처](https://learn.microsoft.com/windows/win32/api/windows.graphics.capture.interop/nf-windows-graphics-capture-interop-igraphicscaptureiteminterop-createforwindow)

## 편집 기능 추가 전 측정

윈도우 11의 1920×1080 단일 모니터에서 각 모드를 5회 측정했습니다. 단축키를 누르거나 마우스 선택을 마친 뒤 미리보기의 픽셀을 확인하기까지 걸린 시간의 중앙값입니다.

| 모드 | 미리보기까지 |
| --- | ---: |
| 전체 화면 | 87 ms |
| 드래그 영역 (318×149) | 93 ms |
| 일부 가려진 창 (360×240) | 184 ms |

실행 파일은 약 186 KiB입니다. 프로세스 작업 집합은 시작 직후 약 8~9 MiB, 첫 창 캡처의 미리보기를 닫은 직후 약 30 MiB였습니다.

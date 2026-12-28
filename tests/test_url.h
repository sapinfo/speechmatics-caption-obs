// 시험 빌드에만 강제로 include 되어 플러그인의 접속 주소를 로컬 가짜 서버로 바꾼다
#pragma once
const char *test_rt_url();
#define SPEECHMATICS_RT_URL test_rt_url()

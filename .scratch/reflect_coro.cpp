#include <coroutine>
#include <cstdio>
#include <utility>
#include <cstdio>
#include <atomic>
#include <thread>
struct Task { struct promise_type { auto get_return_object(){return Task{std::coroutine_handle<promise_type>::from_promise(*this)};} auto initial_suspend(){return std::suspend_always{};} auto final_suspend()noexcept{return std::suspend_always{};} void return_void()noexcept{} void unhandled_exception()noexcept{}}; Task()=default; explicit Task(std::coroutine_handle<promise_type> h):h_(h){} Task(const Task&)=delete; Task(Task&& o)noexcept:h_(std::exchange(o.h_,{})){} ~Task(){if(h_)h_.destroy();} auto native_handle()noexcept{return std::coroutine_handle<>{h_};}; private: std::coroutine_handle<promise_type> h_{}; };
struct S{ std::atomic<int>* p{nullptr}; };
static Task tick(S* s){ int v=s->p->load(); std::fprintf(stderr,"tick s=%p p=%p v=%d\n",(void*)s,(void*)s->p->load(),v); s->p->store(7); co_return; }
int main(){ std::atomic<int> a{0}; S s{&a}; auto t=tick(&s); t.native_handle().resume(); std::fprintf(stderr,"a=%d\n",a.load()); return a.load()==7?0:1; }

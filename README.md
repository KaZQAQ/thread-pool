![CI](https://github.com/KaZQAQ/thread-pool/actions/workflows/ci.yml/badge.svg)

线程池的思路是：

提前创建固定数量的线程，让线程反复从任务队列中取任务执行。

第一步：理解 packaged_task 和 future
可以把它们理解成一对：

- std::packaged_task：包装一个函数，执行它时保存返回结果。
- std::future：让调用者在之后获取这个结果。

例如：

```c++
#include <iostream>
#include <future>

int main() {
    std::packaged_task<int()> task([]() {
        return 42;
    });

    std::future<int> result = task.get_future();

    task(); // 执行任务

    std::cout << result.get() << '\n'; // 42
}
```

## 已知限制

- 不得在 worker 线程内部析构 `ThreadPool`（会触发 `std::terminate`）。
  在任务中如需关闭，调用 `stop()` 即可；析构请由持有池子的线程完成。
- `stop()` 的语义是"排空队列中已有的任务后退出"，不会丢弃已提交的任务。
- `submit()` 在池子已关闭时抛 `std::runtime_error`，而不是返回无效 future。

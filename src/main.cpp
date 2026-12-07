#include <iostream>
#include "thread_pool.hpp"

int add(int x, int y) {
    return x + y;
}

int main() {
    ThreadPool pool(10);

    auto future1 = pool.submit([]() {
        return 42;
    });

    auto future2 = pool.submit([]() {
        return 100 + 200;
    });

    auto future3 = pool.submit([a = 3, b =  4](){ return add(a, b); });

    std::cout << future1.get() << '\n';
    std::cout << future2.get() << '\n';
    std::cout << future3.get() << '\n';

}
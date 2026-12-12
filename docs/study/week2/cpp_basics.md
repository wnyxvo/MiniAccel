# 第 1 天下半节 · 用四个数读懂 C++

今天先自己做一次逐项加法。明天再把工作交给 MiniAccel。请先按[上半节](getting_started.md)完成构建，这样 `build/week2-learn` 目录已经存在。

## 1. 写一个可以独立运行的文件

打开文本编辑器，在项目的 `build/week2-learn` 下新建 `sum.cpp`。也可以在项目根目录运行 `nano build/week2-learn/sum.cpp`，粘贴下面的内容，按 Ctrl+O、回车保存，按 Ctrl+X 退出。只复制代码框内部。练习文件放在构建目录，清理该目录时会一起消失。

```cpp
#include <cstddef>
#include <iostream>
#include <vector>

int main() {
  std::vector<float> a = {1, 2, 3, 4};
  std::vector<float> b = {10, 20, 30, 40};
  if (a.size() != b.size()) {
    std::cerr << "size mismatch\n";
    return 1;
  }

  for (std::size_t i = 0; i < a.size(); ++i) {
    const float sum = a[i] + b[i];
    std::cout << i << " -> " << sum << '\n';
  }
  return 0;
}
```

回到终端，运行两条命令。第一条编译一个文件，`-o` 后面指定输出文件名。第二条运行刚生成的程序。

```sh
g++ -std=c++17 -Wall -Wextra build/week2-learn/sum.cpp -o build/week2-learn/sum
./build/week2-learn/sum
```

```text
0 -> 11
1 -> 22
2 -> 33
3 -> 44
```

## 2. 顺着执行顺序读

`#include` 让编译器看到库提供的声明。`<iostream>` 提供输入输出，`<vector>` 提供可变长度的数组。`std` 是标准库的命名空间，用来区分不同库的同名成员。`std::cout` 就是标准库的输出对象。

程序从 `main` 函数开始。函数把多条操作组织在一起，圆括号放参数，花括号包住函数体。开头的 `int` 指明它返回一个整数。分号通常标记一条语句结束。`return` 立即离开函数，所以长度不一致时循环根本不会执行。

`std::vector<float> a` 声明一个叫 a 的容器。尖括号里的 `float` 指每项都是能表示小数的浮点数。`a.size()` 调用 a 的成员函数，得到元素个数 4。`a[0]` 取第一项，`a[3]` 取最后一项。访问 `a[4]` 已经越界，程序可能给出错误值，也可能崩溃。

把 `for` 的圆括号拆开看。

| 部分 | 读法 | 执行时机 |
|---|---|---|
| `std::size_t i = 0` | 定义一个用于计数的非负整数 i，初值为 0 | 只在开始时执行一次 |
| `i < a.size()` | i 还小于元素个数吗 | 每次进入循环体之前 |
| `++i` | i 增加 1 | 每轮执行完循环体之后 |

当 i 为 2，程序读出 3 和 30，算出 33。`const` 表示本轮不能再修改 sum。下一轮会重新创建一个 sum。`<<` 将右边的值送到输出流，`'\n'` 换行。双引号里的 `" -> "` 只是要打印的文本。

**动手改一次**　删掉 b 里的最后一个数和前面的逗号，保存、重新编译再运行，紧接着输入 `echo $?`。你应该看到 `size mismatch` 和退出码 1。`!=` 表示不相等，`==` 判断是否相等，单个 `=` 常用于赋值。恢复原文件后再编译。

## 3. 地址、指针和引用

下面是可放在 `main` 内部的节选。先猜最后一行显示什么。

```cpp
int value = 7;
int* pointer = &value;
int& alias = value;
*pointer = 9;
alias = alias + 1;
std::cout << value << '\n';
```

内存由许多可以编号的字节组成。一个变量占用其中一段空间。`&value` 取这段空间的起始地址。`int*` 表示“存放一个指向 int 的地址”，`*pointer` 表示“访问该地址对应的 int”。`int& alias` 给原变量起了另一个名字。因此先改成 9，再加 1，最终打印 10。若把第三行换成 `int alias = value;`，alias 会保存独立副本，最后 value 是 9。

指针只说明去哪里访问。地址对应的对象一旦销毁，继续使用旧指针就可能访问无效内存。`nullptr` 表示不指向对象，不能对它解引用。后面遇到 `void*`，可以先读成“这里有个地址，类型信息需要调用者提供”。

## 4. 从变量走到对象

类描述一类对象可以保存哪些数据、执行哪些操作。`class` 和 `struct` 都能定义类，前者默认成员私有，后者默认公开。`public` 下的方法可以由调用者直接使用。下面每一行都能在本项目找到相似写法。

| 写法 | 在这里怎么读 |
|---|---|
| `miniaccel::Runtime runtime;` | 用 MiniAccel 的 Runtime 类型创建一个名叫 runtime 的对象 |
| `runtime.initialize()` | 通过对象本身调用方法，用点号 |
| `device->createContext()` | 通过指针或智能指针调用方法，相当于 `(*device).createContext()` |
| `auto status = runtime.initialize();` | 编译器从右侧推断类型，这里是 Status |
| `const Command& command` | 通过只读引用借用已有命令，省去复制 |
| `Opcode::Copy` | 从一组有名字的可选值中选出复制操作 |
| `if (!status.ok())` | `!` 取反，操作失败时进入这个分支 |
| `// ...` | 行内说明，编译器忽略它 |

## 5. 为什么智能指针会影响程序何时结束

对象进入作用域时可以取得资源，退出作用域时析构函数自动清理它。这种把资源交给对象管理的做法称为 RAII。例如锁对象离开花括号时会自动解锁，即使中途 `return` 也会执行清理。

`unique_ptr<T>` 表示独占对象。`shared_ptr<T>` 允许多个持有者一起维持对象的生命。假设手里有一个 Buffer 的 `shared_ptr`，复制一份给任务，再对自己的那份调用 `reset()`，任务还有一份，对象就仍然存在。最后一份强引用释放时才会销毁对象。`weak_ptr<T>` 只观察，不延长寿命。调用它的 `lock()` 可以尝试取得强引用，若对象已销毁则得到空指针。

这里容易混淆两件事。智能指针能让内存继续存在。若两个线程同时修改其中同一个数字，仍需要另外安排顺序。第 3 天会用 Event 来做这件事。

[下一课 · 第一次提交任务](runtime_and_lifecycle.md)

# Final Semester Project for Computer programming 2026.

The repository holds the code for a clone of Redis written in C++.


# How to get up and running


1. Build the server first

```sh
make server
./server
```


2. Build the cli client

```sh
make client
./client
```

3. Build the demo app (todo)


```sh
g++ -std=c++17 -I"$(brew --prefix)/include" -Iexample -Iinclude \
         example/todo.cpp include/resp.cpp include/client.cpp \
         -o todo

./todo
```



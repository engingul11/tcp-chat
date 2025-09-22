# TCP Client / Server Project

This project is a simple **TCP-based chat and file transfer system** written in C++.  
Clients can connect to the server to exchange messages, upload files, and download files.

---

## 🚀 Features
- Supports multiple simultaneous clients.
- `/ls` lists available files on the server.
- `/put <filename>` uploads a file from the client to the server.
- `/get <filename>` downloads a file from the server to the client.
- Admin password required for control.

---

## 🔧 Compilation

### Linux / macOS
```bash
cd tcp
g++ -std=c++17 server.cpp -o server
g++ -std=c++17 client.cpp -o client

Windows (MSVC)
cd tcp
cl /std:c++17 server.cpp ws2_32.lib
cl /std:c++17 client.cpp ws2_32.lib

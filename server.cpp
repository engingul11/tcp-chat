// server.cpp — cross-platform TCP (chat + /put + /ls + /get)
// Startup password is "*****". Clients do NOT enter any password.

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
  #define _WINSOCK_DEPRECATED_NO_WARNINGS
  #include <winsock2.h>
  #include <ws2tcpip.h>
  #include <conio.h>
  using ssize_t = long long;
  #define CLOSESOCK ::closesocket
  #define SHUT_BOTH SD_BOTH
  static int getsockerr(){ return WSAGetLastError(); }
#else
  #include <sys/types.h>
  #include <sys/socket.h>
  #include <netinet/in.h>
  #include <netdb.h>
  #include <arpa/inet.h>
  #include <unistd.h>
  #include <termios.h>
  #define CLOSESOCK ::close
  #define SHUT_BOTH SHUT_RDWR
  static int getsockerr(){ return errno; }
#endif

using namespace std;
namespace fs = std::filesystem;

static string lower(string s){ transform(s.begin(), s.end(), s.begin(), [](unsigned char c){ return (char)tolower(c); }); return s; }
static string trim(const string& s){ size_t a=s.find_first_not_of(" \t\r\n"), b=s.find_last_not_of(" \t\r\n"); return a==string::npos?string():s.substr(a,b-a+1); }
static bool is_uint(const string& s){ if(s.empty()) return false; for(char c:s) if(c<'0'||c>'9') return false; return true; }

static ssize_t send_all(int fd, const string& s){
  const char* p=s.data(); size_t left=s.size();
  while(left){
#ifdef _WIN32
    int g = ::send(fd, p, (int)left, 0);
#else
    ssize_t g = ::send(fd, p, left, 0);
#endif
    if (g<=0) return -1;
    p += g; left -= (size_t)g;
  }
  return (ssize_t)s.size();
}

static bool read_line(int fd, string& acc, string& out){
  for(;;){
    size_t p = acc.find('\n');
    if (p!=string::npos){ out=acc.substr(0,p); acc.erase(0,p+1); return true; }
    char buf[4096];
#ifdef _WIN32
    int r = ::recv(fd, buf, (int)sizeof buf, 0);
#else
    ssize_t r = ::recv(fd, buf, sizeof buf, 0);
#endif
    if (r<=0) return false;
    acc.append(buf, buf+(size_t)r);
  }
}

static string base_only(const string& name){ fs::path p=fs::u8path(name); return p.filename().u8string(); }
static void ensure_uploads(){ std::error_code ec; fs::create_directories("uploads", ec); }
static void ensure_downloads(){ std::error_code ec; fs::create_directories("downloads", ec); }

struct FileRec{ string name; fs::path path; size_t size{}; };

static bool send_file(int cfd, const FileRec& rec){
  ifstream in(rec.path, ios::binary); if(!in){ cerr<<"[GET ] cannot open: "<<rec.path.string()<<"\n"; return false; }
  string hdr = string("FILEDATA ")+rec.name+" "+to_string((unsigned long long)rec.size)+"\n";
  if (send_all(cfd, hdr)<0) return false;
  char buf[64*1024];
  while(in){ in.read(buf,sizeof buf); streamsize g=in.gcount(); if(g>0){ if(send_all(cfd, string(buf,(size_t)g))<0) return false; } }
  return true;
}

static bool recv_file_to(int cfd, string& acc, size_t size, const fs::path& path){
  ofstream out(path, ios::binary); if(!out){ cerr<<"[UPLD] cannot create: "<<path.string()<<"\n"; return false; }
  while(size && !acc.empty()){ size_t n=min(size, acc.size()); out.write(acc.data(), (streamsize)n); acc.erase(0,n); size-=n; }
  char buf[64*1024];
  while(size){
#ifdef _WIN32
    int g = ::recv(cfd, buf, (int)min<size_t>(size,sizeof buf), 0);
#else
    ssize_t g = ::recv(cfd, buf, min<size_t>(size,sizeof buf), 0);
#endif
    if (g<=0) return false;
    out.write(buf, g); size -= (size_t)g;
  }
  return true;
}

struct Client{ int fd; string nick; };
static vector<Client> g_clients;
static vector<FileRec> g_files;
static mutex g_mu;
static int g_listen_fd=-1;

static void broadcast(const string& line, int except_fd=-1){
  lock_guard<mutex> lk(g_mu);
  for (auto& c: g_clients) if (c.fd!=except_fd) send_all(c.fd, line);
}

// ---------- hidden password ----------
static string read_password_hidden(const string& prompt){
#ifdef _WIN32
  cerr<<prompt; string s;
  for(;;){
    int ch=_getch();
    if(ch=='\r'||ch=='\n'){ cerr<<"\n"; break; }
    else if(ch==8){ if(!s.empty()){ s.pop_back(); cerr<<"\b \b"; } }
    else { s.push_back((char)ch); cerr<<'*'; }
  } return s;
#else
  cerr<<prompt; termios oldt{}; tcgetattr(STDIN_FILENO,&oldt);
  termios newt=oldt; newt.c_lflag&=~ECHO; tcsetattr(STDIN_FILENO,TCSANOW,&newt);
  string s; getline(cin,s); tcsetattr(STDIN_FILENO,TCSANOW,&oldt); return s;
#endif
}

// admin input thread 
static void admin_loop(){
  string line;
  while(g_listen_fd>=0 && getline(cin,line)){
    if(line=="/quit"){
      cerr<<"[QUIT] shutting down\n";
      if(g_listen_fd>=0){ ::shutdown(g_listen_fd,SHUT_BOTH); CLOSESOCK(g_listen_fd); g_listen_fd=-1; }
      lock_guard<mutex> lk(g_mu);
      for(auto& c: g_clients){ ::shutdown(c.fd,SHUT_BOTH); CLOSESOCK(c.fd); }
      g_clients.clear();
      break;
    }

    // admin-only /ls
    if(line=="/ls"){
      lock_guard<mutex> lk(g_mu);
      std::ostringstream out;
      out << "FILES " << (unsigned long long)g_files.size() << "\n";
      for(size_t i=0;i<g_files.size();++i){
        const auto& f=g_files[i];
        out << "F " << (unsigned long long)i << " " << f.name
            << " " << (unsigned long long)f.size << "\n";
      }
      std::cerr << "[LS  ] (admin)\n" << out.str() << std::flush;
      continue; //not broadcast
    }

    // admin-only /get <idx or name> (silent)
    if(line.rfind("/get ", 0) == 0){
      std::string arg = trim(line.substr(5));
      if(arg.empty()){
        std::cerr << "[GET ] usage: /get <index|name>\n";
        continue;
      }
      FileRec rec; bool found=false;
      {
        lock_guard<mutex> lk(g_mu);
        if(is_uint(arg)){
          size_t idx=(size_t)stoull(arg);
          if(idx<g_files.size()){ rec=g_files[idx]; found=true; }
        }else{
          for(const auto& f: g_files) if(f.name==arg){ rec=f; found=true; break; }
        }
      }
      if(!found){
        std::cerr << "[GET ] no such file: " << arg << "\n";
        continue;
      }
      ensure_downloads();
      fs::path dst = fs::u8path(std::string("downloads/")+rec.name);
      std::error_code ec;
      fs::copy_file(rec.path, dst, fs::copy_options::overwrite_existing, ec);
      if(ec){
        std::cerr << "[GET ] copy failed -> " << dst.string() << " (" << ec.message() << ")\n";
      }else{
        std::cerr << "[GET ] (admin) saved -> " << dst.string() << " (" << rec.size << " B)\n";
      }
      continue; // definitely no broadcast
    }

    // admin message -> broadcast
    broadcast("[server] "+line+"\n");
  }
}

// per client
static void handle_client(int cfd){
  string acc,nick;
  if(!read_line(cfd, acc, nick)){ CLOSESOCK(cfd); return; }

  { lock_guard<mutex> lk(g_mu); g_clients.push_back({cfd,nick}); }
  broadcast("[server] "+nick+" joined\n");
  cerr<<"[JOIN] "<<nick<<"\n";

  string line;
  while(read_line(cfd, acc, line)){
    if(line=="/quit") break;
    const string cmd = lower(trim(line));

    // /ls
    if(cmd=="ls" || cmd=="/ls"){
      lock_guard<mutex> lk(g_mu);
      string out = string("FILES ")+to_string((unsigned long long)g_files.size())+"\n";
      for(size_t i=0;i<g_files.size();++i){
        const auto& f=g_files[i];
        out += "F "+to_string((unsigned long long)i)+" "+f.name+" "+to_string((unsigned long long)f.size)+"\n";
      }
      send_all(cfd, out);
      std::cerr << "[LS  ] requested by client fd=" << cfd << "\n" << out << std::flush;
      continue;
    }

    // /get <idx or name>
    if(cmd.rfind("get ",0)==0 || cmd.rfind("/get ",0)==0){
      string arg = trim(line.substr(line.find(' ')+1));
      FileRec rec; bool found=false;
      if(is_uint(arg)){ size_t idx=(size_t)stoull(arg); lock_guard<mutex> lk(g_mu); if(idx<g_files.size()){ rec=g_files[idx]; found=true; } }
      else { lock_guard<mutex> lk(g_mu); for(const auto& f:g_files) if(f.name==arg){ rec=f; found=true; break; } }
      if(!found){ send_all(cfd,"ERR nofile\n"); continue; }
      cerr<<"[GET ] "<<nick<<" <= "<<rec.name<<" ("<<rec.size<<" B)\n";
      if(!send_file(cfd, rec)){ send_all(cfd,"ERR send\n"); continue; }

      // Client confirmation
      send_all(cfd, string("OK get ")+rec.name+"\n");

      // Notify others (exclude requester)
      {
        ostringstream note;
        note << "[server] " << nick << " downloaded: " << rec.name << " (" << (unsigned long long)rec.size << " B)\n";
        broadcast(note.str(), cfd);
      }

      continue;
    }

    // FILE(upload)
    if(line.rfind("FILE ",0)==0){
      istringstream is(line); string tag,name; size_t sz=0; is>>tag>>name>>sz;
      if(tag!="FILE"||name.empty()||!is){ send_all(cfd,"ERR bad\n"); continue; }
      ensure_uploads();
      string safe=base_only(name);
      string p_utf8 = string("uploads/")+to_string((unsigned long long)time(nullptr))+"_"+safe;
      fs::path path = fs::u8path(p_utf8);
      bool ok = recv_file_to(cfd, acc, sz, path);
      if(ok){
        { lock_guard<mutex> lk(g_mu); g_files.push_back({safe,path,sz}); }
        send_all(cfd, string("OK uploaded ")+safe+" "+to_string((unsigned long long)sz)+"\n");
        cerr<<"[UPLD] "<<nick<<" -> "<<safe<<" ("<<sz<<" B) saved: "<<path.string()<<"\n";
        // notify others
        { ostringstream msg; msg<<"[server] "<<nick<<" uploaded: "<<safe<<" ("<<sz<<" B)\n"; broadcast(msg.str(), cfd); }
      }else{
        std::error_code ec; fs::remove(path, ec);
        send_all(cfd,"ERR recv\n");
        cerr<<"[UPLD] "<<nick<<" -> "<<safe<<" FAILED\n";
      }
      continue;
    }

    // normal chat
    cerr<<"[MSG] "<<nick<<": "<<line<<"\n";
    broadcast("["+nick+"] "+line+"\n");
  }

  // remove client
  {
    lock_guard<mutex> lk(g_mu);
    auto it = remove_if(g_clients.begin(), g_clients.end(), [&](auto& c){ return c.fd==cfd; });
    g_clients.erase(it, g_clients.end());
  }

  // log who left
  std::cerr << "[LEFT] " << nick << "\n";

  broadcast("[server] "+nick+" left\n");
  ::shutdown(cfd, SHUT_BOTH);
  CLOSESOCK(cfd);
}

struct WSA_RAII{
#ifdef _WIN32
  WSADATA wsa{};
  WSA_RAII(){ WSAStartup(MAKEWORD(2,2), &wsa); }
  ~WSA_RAII(){ WSACleanup(); }
#else
  WSA_RAII(){} ~WSA_RAII() {}
#endif
};

int main(){
  WSA_RAII _wsa_;
  const string must="*****";
  string got = read_password_hidden("Admin password: ");
  if(got!=must){ cerr<<"wrong password\n"; return 1; }

  int s = ::socket(AF_INET, SOCK_STREAM, 0);
  if(s<0){ cerr<<"socket err "<<getsockerr()<<"\n"; return 1; }
  int opt=1; setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (char*)&opt, sizeof opt);

  sockaddr_in addr{}; addr.sin_family=AF_INET; addr.sin_port=htons(5555); addr.sin_addr.s_addr=htonl(INADDR_ANY);
  if(::bind(s,(sockaddr*)&addr,sizeof addr)<0){ cerr<<"bind err "<<getsockerr()<<"\n"; CLOSESOCK(s); return 1; }
  if(::listen(s,16)<0){ cerr<<"listen err "<<getsockerr()<<"\n"; CLOSESOCK(s); return 1; }

  g_listen_fd=s; cerr<<"[LISTEN] 0.0.0.0:5555\n";
  thread(admin_loop).detach();

  while(g_listen_fd>=0){
    sockaddr_in cli{}; socklen_t clen=sizeof cli;
    int cfd = ::accept(s,(sockaddr*)&cli,&clen);
    if(cfd<0){ if(g_listen_fd<0) break; cerr<<"accept err "<<getsockerr()<<"\n"; continue; }
    thread(handle_client, cfd).detach();
  }

  if(s>=0) CLOSESOCK(s);
  return 0;
}

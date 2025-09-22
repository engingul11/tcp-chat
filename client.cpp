// client.cpp — cross-platform TCP (/ls, /get, /put)

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
  #define _WINSOCK_DEPRECATED_NO_WARNINGS
  #include <winsock2.h>
  #include <ws2tcpip.h>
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
  #define CLOSESOCK ::close
  #define SHUT_BOTH SHUT_RDWR
  static int getsockerr(){ return errno; }
#endif

using namespace std;
namespace fs = std::filesystem;

static string trim(const string& s){ size_t a=s.find_first_not_of(" \t\r\n"), b=s.find_last_not_of(" \t\r\n"); return a==string::npos?string():s.substr(a,b-a+1); }
static string lower(string s){ transform(s.begin(), s.end(), s.begin(), [](unsigned char c){ return (char)tolower(c); }); return s; }

static ssize_t send_all(int fd, const string& s){
  const char* p=s.data(); size_t left=s.size();
  while(left){
#ifdef _WIN32
    int g=::send(fd,p,(int)left,0);
#else
    ssize_t g=::send(fd,p,left,0);
#endif
    if(g<=0) return -1;
    p+=g; left-=(size_t)g;
  }
  return (ssize_t)s.size();
}

static bool read_line(int fd, string& acc, string& out){
  for(;;){
    size_t p=acc.find('\n');
    if(p!=string::npos){ out=acc.substr(0,p); acc.erase(0,p+1); return true; }
    char buf[4096];
#ifdef _WIN32
    int r=::recv(fd,buf,(int)sizeof buf,0);
#else
    ssize_t r=::recv(fd,buf,sizeof buf,0);
#endif
    if(r<=0) return false;
    acc.append(buf, buf+(size_t)r);
  }
}

static string now_ts(){
  time_t t=time(nullptr); tm tmv{};
#ifdef _WIN32
  localtime_s(&tmv,&t);
#else
  localtime_r(&t,&tmv);
#endif
  char buf[64]; strftime(buf,sizeof buf,"%Y%m%d_%H%M%S",&tmv); return buf;
}

static void save_file_stream(int fd, string& acc, const string& name, size_t size){
  std::error_code ec; fs::create_directories("downloads", ec);
  string out_utf8 = string("downloads/")+now_ts()+"_"+name;
  fs::path outp = fs::u8path(out_utf8);
  ofstream f(outp, ios::binary); if(!f){ cerr<<"[get] kayit hatasi\n"; return; }
  while(size && !acc.empty()){ size_t n=min(size, acc.size()); f.write(acc.data(), (streamsize)n); acc.erase(0,n); size-=n; }
  char buf[64*1024];
  while(size){
#ifdef _WIN32
    int r=::recv(fd, buf, (int)min<size_t>(size,sizeof buf), 0);
#else
    ssize_t r=::recv(fd, buf, (int)min<size_t>(size,sizeof buf), 0);
#endif
    if(r<=0){ cerr<<"[get] recv hata\n"; break; }
    f.write(buf,r); size-=(size_t)r;
  }
  if(size==0) cout<<"[get] kaydedildi: "<<outp.string()<<"\n";
}

static void recv_loop(int fd, atomic<bool>& alive){
  string acc; char buf[4096];
  while(alive.load()){
#ifdef _WIN32
    int n=::recv(fd,buf,sizeof buf,0);
#else
    ssize_t n=::recv(fd,buf,sizeof buf,0);
#endif
    if(n<=0){ cerr<<"[server kapatti]\n"; break; }
    acc.append(buf, buf+n);
    size_t p;
    while((p=acc.find('\n'))!=string::npos){
      string line=acc.substr(0,p); acc.erase(0,p+1);
      if(line.rfind("FILEDATA ",0)==0){
        istringstream is(line); string tag,name; unsigned long long sz=0; is>>tag>>name>>sz;
        if(tag=="FILEDATA" && !name.empty()){ save_file_stream(fd, acc, name, (size_t)sz); continue; }
      }
      cout<<line<<"\n";
    }
  }
  alive.store(false);
}

static bool put_file(int sock, const string& path_in){
  std::error_code ec; fs::path p=fs::u8path(path_in);
  if(!fs::is_regular_file(p,ec)){ cerr<<"[put] yok: "<<path_in<<"\n"; return false; }
  string name=p.filename().u8string();
  uintmax_t sz=fs::file_size(p,ec); if(ec){ cerr<<"[put] boyut hatasi\n"; return false; }
  if(send_all(sock, string("FILE ")+name+" "+to_string((unsigned long long)sz)+"\n")<0) return false;
  ifstream in(p, ios::binary); char buf[64*1024];
  while(in){ in.read(buf,sizeof buf); streamsize g=in.gcount(); if(g<=0) break; if(send_all(sock,string(buf,(size_t)g))<0) return false; }
  cout<<"[put] gonderildi: "<<name<<" ("<<sz<<" B)\n"; return true;
}
struct WSA_RAII{
#ifdef _WIN32
  WSADATA wsa{};
  WSA_RAII(){ WSAStartup(MAKEWORD(2,2), &wsa); }
  ~WSA_RAII(){ WSACleanup(); }
#else
  WSA_RAII(){} ~WSA_RAII(){}
#endif
};

int main(int argc, char** argv){
  if(argc<3){ cerr<<"Kullanim: "<<argv[0]<<" <host> <nick>\n"; return 1; }
  WSA_RAII _wsa_;
  const char* host=argv[1]; string nick=argv[2];

  int s = ::socket(AF_INET, SOCK_STREAM, 0);
  if(s<0){ cerr<<"socket err "<<getsockerr()<<"\n"; return 1; }

  sockaddr_in addr{}; addr.sin_family=AF_INET; addr.sin_port=htons(5555);
  if(::inet_pton(AF_INET, host, &addr.sin_addr)<=0){
    hostent* he=gethostbyname(host); if(!he){ cerr<<"resolve err\n"; CLOSESOCK(s); return 1; }
    memcpy(&addr.sin_addr, he->h_addr, he->h_length);
  }
  if(::connect(s,(sockaddr*)&addr,sizeof addr)<0){ cerr<<"connect err "<<getsockerr()<<"\n"; CLOSESOCK(s); return 1; }

  if(send_all(s, nick+"\n")<0){ cerr<<"nick send err\n"; CLOSESOCK(s); return 1; }

  atomic<bool> alive{true};
  thread th(recv_loop, s, ref(alive));

  string line;
  while(alive.load() && getline(cin,line)){
    string t=trim(line); if(t=="/quit") break;

    if(lower(t)=="ls" || lower(t)=="/ls"){ if(send_all(s,"/ls\n")<0) break; continue; }
    if(lower(t).rfind("/get ",0)==0){ if(send_all(s,t+"\n")<0) break; continue; }
    if(lower(t).rfind("/put ",0)==0){
      string path=trim(t.substr(5)); if(path.empty()){ cerr<<"kullanim: /put <dosya>\n"; continue; }
      if(!put_file(s,path)) cerr<<"[put] basarisiz\n";
      continue;
    }

    if(send_all(s, line+"\n")<0) break;
  }

  alive.store(false);
  ::shutdown(s, SHUT_BOTH); CLOSESOCK(s);
  th.join();
  return 0;
}

#pragma once
#include "defines.h"

#include <deque>
#include <functional>
#include <initializer_list>
#include <map>
#include <stdint.h>
#include <stdlib.h>
#include <string>

namespace Socket {
  class Connection;
}

namespace Util{
  bool isDirectory(const std::string &path);
  bool createPathFor(const std::string & file, bool silent = false);
  bool createPath(const std::string & path, bool silent = false);
  bool stringScan(const std::string &src, const std::string &pattern, std::deque<std::string> &result);
  void stringToLower(std::string &val);
  size_t replace(std::string &str, const std::string &from, const std::string &to);
  void stringTrim(std::string &val);
  std::string argStr(const std::deque<std::string> & args);
  std::string argStr(const char *const *args);
  void splitString(const std::string & val, char delim, std::deque<std::string> & result);
  void shellSplit(const std::string & val, std::deque<std::string> & result);
  bool externalWriter(const std::string & file, Socket::Connection & conn, bool append = false);
  bool atomicWriteFile(const std::string & file, std::function<bool(int)> cb);
  bool atomicWriteFile(const std::string & file, const std::string & contents);

  int64_t expBackoffMs(const size_t currIter, const size_t maxIter, const int64_t maxWait);

  void getRandomBytes(void * dest, size_t len);
  std::string getRandomAlphanumeric(size_t len);
  std::string generateUUID();

  uint64_t ftell(FILE *stream);
  uint64_t fseek(FILE *stream, uint64_t offset, int whence);

  bool sysSetNrOpenFiles(int n);

  size_t pixfmtToSize(const std::string & pixfmt, size_t width, size_t height);

  void nameThread(const std::string & name);

  void hexDump(std::ostream & ostrm, const char *ptr, size_t len, size_t indent = 0, bool newLineOnStartCode = false);

  /// Parses a resolution string to integers by reference, returning true if parsing succeeded.
  bool parseResolutionString(const std::string & resStr, uint32_t & width, uint32_t & height);

  class DataCallback{
  public:
    virtual void dataCallback(const char *ptr, size_t size){
      INFO_MSG("default callback, size: %zu", size);
    }
    virtual size_t getDataCallbackPos() const{return 0;}
    virtual ~DataCallback(){};
  };

  extern Util::DataCallback defaultDataCallback;

  // Forward declaration
  class FieldAccX;

  /// Helper class that maintains a resizeable pointer and will free it upon deletion of the class.
  class ResizeablePointer{
  public:
    ResizeablePointer() {}
    ResizeablePointer(const void *const data, const size_t len, bool copy = true);
    ResizeablePointer(const ResizeablePointer & rhs);
    ResizeablePointer& operator= (const ResizeablePointer& rhs);
    ~ResizeablePointer();
    inline size_t &size(){return currSize;}
    inline const size_t size() const{return currSize;}
    bool assign(const void *p, size_t l);
    bool assign(const std::string &str);
    bool append(const void *p, size_t l);
    bool append(const std::string &str);
    bool append(const ResizeablePointer &rhs);
    bool appendNull(size_t l);
    bool allocate(uint32_t l);
    void shift(size_t byteCount);
    void swap(ResizeablePointer & rhs);
    uint32_t rsize();
    bool readOnly() const;
    void truncate(const size_t newLen);
    inline operator char *(){return (char *)ptr;}
    inline operator const char *() const{return (const char *)ptr;}
    inline operator void *(){return ptr;}
    bool operator==(const ResizeablePointer & rhs) const;
    bool operator<(const ResizeablePointer & rhs) const;

  private:
    void *ptr{0};
    size_t currSize{0};
    size_t maxSize{0};
    bool ro{false};
  };

  void logParser(
    int in, int out, bool colored,
    std::function<void(const std::string &, const std::string &, const std::string &, uint64_t, const std::string &, const std::string &)> callback = 0);
  void redirectLogsIfNeeded();
  pid_t startConverted(const std::deque<std::string> & args, Socket::Connection & conn);
  void logConverter(int inErr, int inOut, int out, const char *progName, pid_t pid);

  /// Holds type, size and offset for RelAccX class internal data fields.
  class RelAccXFieldData {
    public:
      uint8_t type{0};
      uint32_t size{0};
      uint32_t offset{0};
      RelAccXFieldData() {}
      RelAccXFieldData(uint8_t t, uint32_t s, uint32_t o) {
        type = t;
        size = s;
        offset = o;
      }
      operator bool() const { return type && size; }
  };

  class RelAccXFieldDesc {
    public:
      std::string name;
      uint8_t type{0};
      uint32_t size{0};
      RelAccXFieldDesc() {}
      RelAccXFieldDesc(const std::string & n, uint8_t t, uint32_t s = 0) {
        name = n;
        type = t;
        size = s;
      }
  };

#define RAX_NESTED 0x01
#define RAX_UINT 0x10
#define RAX_INT 0x20
#define RAX_16UINT 0x11
#define RAX_16INT 0x21
#define RAX_32UINT 0x13
#define RAX_32INT 0x23
#define RAX_64UINT 0x17
#define RAX_64INT 0x27
#define RAX_STRING 0x30
#define RAX_32STRING 0x31
#define RAX_64STRING 0x32
#define RAX_128STRING 0x33
#define RAX_256STRING 0x34
#define RAX_512STRING 0x35
#define RAX_RAW 0x40
#define RAX_256RAW 0x44
#define RAX_512RAW 0x45
#define RAX_DTSC 0x50

  /// Reliable Access class.
  /// Provides reliable access to memory data structures, using dynamic static offsets and a status
  /// field.
  /// All internal fields are host byte order (since no out-of-machine accesses happen), except 24
  /// bit fields, which are network byte order.
  /// Data structure:
  ///     1 byte status bit fields (1 = ready, 2 = exit, 4 = reload)
  ///     1 byte field_offset (where the field description starts)
  ///     4 bytes record count - number of records present
  ///     4 bytes record size - bytes per record
  ///     4 bytes record startpos - position of record where ring starts
  ///     8 bytes records deleted - amount of records no longer present
  ///     4 bytes records present - amount of record currently present
  ///     2 bytes record offset
  ///     8 bytes record endpos - index after the last valid record in the buffer
  ///     @field_offset: offset-field_offset bytes fields:
  ///       5 bits field name len (< 32), 3 bits type len (1-5)
  ///       len bytes field name string (< 32 bytes)
  ///       1 byte field type (0x01 = RelAccX, 0x1X = uint, 0x2X = int, 0x3X = string, 0x4X =
  ///       binary)
  ///         if type-len > 1: rest-of-type-len bytes max len
  ///         else, for 0xYX:
  ///           Y=1/2: X+1 bytes maxlen (1-16b)
  ///           Y=3/4: (16 << X) bytes maxlen (16b-256kb)
  ///     record count * record size bytes, in field order:
  ///       0x01: RelAccX record
  ///       0x1X/2X: X+1 bytes (u)int data
  ///       0x3X: max maxlen bytes string data, zero term'd
  ///       0x4X: maxlen bytes binary data
  /// Setting ready means the record size, offset and fields will no longer change. Count may still
  /// go up (not down)
  /// Setting exit means the writer has exited, and readers should exit too.
  /// Setting reload means the writer needed to change fields, and the pointer should be closed and
  /// re-opened through outside means (e.g. closing and re-opening the containing shm page).
  class RelAccX{
  public:
    RelAccX(char *data = NULL, bool waitReady = true);
    // Read-only functions:
    uint32_t getRCount() const;
    uint32_t getRSize() const;
    uint16_t getOffset() const;
    uint32_t getStartPos() const;
    uint64_t getDeleted() const;
    uint64_t getEndPos() const;
    size_t getPresent() const;
    uint32_t getFieldCount() const;
    bool isReady() const;
    bool isExit() const;
    bool isReload() const;
    bool isRecordAvailable(uint64_t recordNo) const;
    bool hasField(const std::string &name) const;
    uint32_t getSize(const std::string &name, uint64_t recordNo = 0) const;

    char *getPointer(const std::string &name, uint64_t recordNo = 0) const;
    char *getPointer(const RelAccXFieldData &fd, uint64_t recordNo = 0) const;

    uint64_t getInt(const std::string &name, uint64_t recordNo = 0) const;
    uint64_t getInt(const RelAccXFieldData &fd, uint64_t recordNo = 0) const;

    bool getBool(const std::string & name, uint64_t recordNo = 0) const;
    bool getBool(const RelAccXFieldData & fd, uint64_t recordNo = 0) const;

    std::string toPrettyString(size_t indent = 0) const;
    std::string toCompactString(size_t indent = 0) const;

    static void calcSizes(std::initializer_list<RelAccXFieldDesc> fields, size_t & headerSize, size_t & recordSize);

    // Read-write functions:
    void addField(const std::string &name, uint8_t fType, uint32_t fLen = 0);
    void addFields(std::initializer_list<RelAccXFieldDesc> fields);
    void setRCount(uint32_t count);
    void setStartPos(uint32_t n);
    void setDeleted(uint64_t n);
    void setEndPos(uint64_t n);
    void setPresent(uint32_t n);
    void setReady();
    void setExit();
    void setReload();
    void setString(const std::string &name, const std::string &val, uint64_t recordNo = 0);
    void setString(const RelAccXFieldData &fd, const std::string &val, uint64_t recordNo = 0);
    void setInt(const std::string &name, uint64_t val, uint64_t recordNo = 0);
    void setInt(const RelAccXFieldData &fd, uint64_t val, uint64_t recordNo = 0);
    void setInts(const std::string &name, uint64_t *values, size_t len);
    void deleteRecords(uint32_t amount);
    void addRecords(uint32_t amount);

    void minimalFrom(const RelAccX &src);
    void copyFieldsFrom(const RelAccX &src, bool minimal = false);
    void flowFrom(const RelAccX &src);

    FieldAccX getFieldAccX(const std::string &fName);
    RelAccXFieldData getFieldData(const std::string &fName) const;

  protected:
    static uint32_t getDefaultSize(uint8_t fType);
    std::map<std::string, RelAccXFieldData> fields;

  private:
    uint32_t * hdrRecordCnt; ///< Number of records that can be stored
    uint32_t * hdrRecordSize; ///< Size in bytes of each record
    uint32_t * hdrStartPos; ///< First record number available
    uint64_t * hdrDeleted; ///< Last record number unavailable
    uint32_t * hdrPresent; ///< Number of records currently present
    uint16_t * hdrOffset; ///< Offset in bytes where records start
    uint64_t * hdrEndPos; ///< Last record available
    char *p;
  };

  class FieldAccX{
  public:
    FieldAccX(RelAccX *_src = NULL, RelAccXFieldData _field = RelAccXFieldData());
    uint64_t uint(size_t recordNo) const;
    std::string string(size_t recordNo) const;
    const char * ptr(size_t recordNo) const;
    void set(uint64_t val, size_t recordNo = 0);
    void set(const std::string &val, size_t recordNo = 0);
    operator bool() const {return src;}

  private:
    RelAccX *src;
    RelAccXFieldData field;
  };
}// namespace Util

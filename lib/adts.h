#pragma once
#include <stdint.h>
#include <string>

namespace aac{
  class adts{
  public:
    adts();
    adts(const char *data, unsigned long len);
    adts(const adts &rhs);
    ~adts();
    adts &operator=(const adts &rhs);
    bool sameHeader(const adts &rhs) const;
    unsigned long getAACProfile() const;
    unsigned long getFrequencyIndex() const;
    unsigned long getFrequency() const;
    unsigned long getChannelConfig() const;
    unsigned long getChannelCount() const;
    unsigned long getHeaderSize() const;
    unsigned long getPayloadSize() const;
    unsigned long getCompleteSize() const;
    unsigned long getSampleCount() const;
    bool hasSync() const;
    char *getPayload();
    std::string toPrettyString() const;
    std::string getInit() const;
    operator bool() const;

  private:
    char *data;
    unsigned long len;
  };

  class AudSpecConf{
  public:
    static uint32_t rate(const std::string & conf);
    static uint16_t channels(const std::string & conf);
    static uint8_t objtype(const std::string & conf);
    static uint16_t samples(const std::string & conf);
  };

}// namespace aac

#include <stdint.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <stdbool.h>
#include <time.h>
#include <math.h>
#include "unused.h"
#include <syslog.h>
#include <getopt.h>
#include "configfile.h"
#include "daemonize.h"
#include "gpio.h"
#include <string.h>
#include <errno.h>

#define DEBUG_ON              (0)
#define CMD_LINE_SIZE         (1024)
#define MAIN_LOOP_WAIT_TIME   (60*5) //in s
#define I2C_ADDRESS           "i2c@76"
#define BME280_ID             0x60

#define I2C_SLAVE             (0x0703)  /* Use to set the slave address */

//#define I2C_DEVICE            "/dev/i2c-1"
#define I2C_SLAVE_ADDR        (0x76)

static void mainLoop(void);
static void build_commandline(double pressureAtSeaLevel, double temperature);

int main(int argc, char* argv[])
{
  int opt;
  char* configFile;
  bool bAsDaemon;
  uint32_t status;

  bAsDaemon = false;
  configFile = NULL;

  while ((opt = getopt(argc, argv, "hdc:")) != -1)
  {
    switch (opt)
    {
      case 'd':
        bAsDaemon = true;
        break;

      case 'c':
        configFile = optarg;
        break;

      case 'h':
      default:
        fprintf(stderr, "usage : %s -c <config file> (-d -> for daemonize)\n", argv[0]);
        exit(EXIT_FAILURE);
    }
  }

  if (configFile == NULL)
  {
    fprintf(stderr, "no config file provided\nExiting...\n");
    exit(EXIT_FAILURE);
  }

  status = configfile_read(configFile);
  if (status != 0)
  {
    exit(EXIT_FAILURE);
  }

  if ((config_scriptName == NULL) || (config_device == NULL))
  {
    fprintf(stderr, "config file is not complete\n");
    exit(EXIT_FAILURE);
  }

  if (bAsDaemon)
  {
    daemonize();
  }

  openlog("bme280", 0, LOG_USER);
  syslog(LOG_INFO, "starting...");

  mainLoop();

  closelog();
  return EXIT_SUCCESS;
}

ssize_t i2c_read_register(uint8_t address, uint8_t* data, uint8_t length)
{
  int fd;
  ssize_t r = -1;

  fd = open(config_device, O_WRONLY);
  if (fd == -1)
  {
    syslog(LOG_EMERG, "ERROR on open device (1)");
    return -1;
  }
  else
  {
    ioctl(fd, I2C_SLAVE, I2C_SLAVE_ADDR);
    r = write(fd, &address, 1);
    if (r != 1)
    {
      syslog(LOG_ERR, "Unable to write address on the device, errno = %d", errno);
      close(fd);
      return -1;
    }
    close(fd);
  }

  //now read the data
  fd = open(config_device, O_RDONLY);
  if (fd == -1)
  {
    syslog(LOG_EMERG, "ERROR on open device (2)");
    return -1;
  }
  else
  {
    ioctl(fd, I2C_SLAVE, I2C_SLAVE_ADDR);
    r = read(fd, data, length);
    if (r != length)
    {
      syslog(LOG_ERR, "Unable to read value on the device, r = %d, errno = %d", r, errno);
    }

    if (DEBUG_ON)
    {
      fprintf(stdout, "(R) 0x%.2x: ", address);
      for (uint32_t i = 0; i < length; i++)
      {
        fprintf(stdout, "0x%.2x ", data[i]);
      }
      fprintf(stdout, "\n");
    }

    close(fd);
    return r;
  }

  return r;
}

ssize_t i2c_write_register(uint8_t address, uint8_t data)
{
  int fd;
  ssize_t s;

  fd = open(config_device, O_WRONLY);
  if (fd == -1)
  {
    syslog(LOG_EMERG, "ERROR on open device (1)");
    return -1;
  }
  else
  {
    uint8_t buffer[2];
    ioctl(fd, I2C_SLAVE, I2C_SLAVE_ADDR);

    buffer[0] = address;
    buffer[1] = data;

    s = write(fd, buffer, 2);
    if (s != 2)
    {
      syslog(LOG_ERR, "uname to write on device");
      close(fd);
      return -1;
    }

    if (DEBUG_ON)
    {
      fprintf(stdout, "(W) 0x%.2x: 0x%.2x\n", address, data);
    }
    close(fd);
  }

  return 1;
}

typedef struct
{
  uint16_t dig_T1;
  int16_t dig_T2;
  int16_t dig_T3;
  uint16_t dig_P1;
  int16_t dig_P2;
  int16_t dig_P3;
  int16_t dig_P4;
  int16_t dig_P5;
  int16_t dig_P6;
  int16_t dig_P7;
  int16_t dig_P8;
  int16_t dig_P9;
  uint8_t dig_H1;
  int16_t dig_H2;
  uint8_t dig_H3;
  int16_t dig_H4;
  int16_t dig_H5;
  int8_t dig_H6;
} trimmingParameter;

trimmingParameter trimParam;

double bme280_getTemperature(trimmingParameter* trimParam, uint32_t temperatureRaw, int32_t* pTFine);
double bme280_getPressure(trimmingParameter* trimParam, int32_t t_fine, uint32_t pressureRaw);
double bme280_getHumidity(trimmingParameter* trimParam, int32_t t_fine, uint32_t humidityRaw);

#define BME280_TEMP_MIN       (-40.0)   // operating range of the sensor (degC)
#define BME280_TEMP_MAX       (85.0)
#define BME280_PRESS_MIN      (300.0)   // hPa
#define BME280_PRESS_MAX      (1100.0)
#define BME280_NVM_WAIT_MAX   (100)     // ms
#define BME280_READ_ATTEMPTS  (3)

static void bme280_waitNvmCopy(void)
{
  uint8_t status = 0x01;
  struct timespec startupTime = { 0, 2000000 }; // start-up time after reset: 2 ms
  struct timespec oneMs = { 0, 1000000 };

  nanosleep(&startupTime, NULL);
  for (uint32_t i = 0; i < BME280_NVM_WAIT_MAX; i++)
  {
    if ((i2c_read_register(0xF3, &status, 1) == 1) && ((status & 0x01) == 0))
    {
      return;
    }
    nanosleep(&oneMs, NULL);
  }
  syslog(LOG_WARNING, "NVM copy still in progress after %d ms", BME280_NVM_WAIT_MAX);
}

// Read a block of registers twice and accept it only if both reads are
// identical. Up to BME280_READ_ATTEMPTS attempts (each one = two reads).
static bool bme280_readStable(uint8_t address, uint8_t* data, uint8_t length)
{
  uint8_t check[32];

  for (uint32_t attempt = 0; attempt < BME280_READ_ATTEMPTS; attempt++)
  {
    if ((i2c_read_register(address, data, length) == length) &&
        (i2c_read_register(address, check, length) == length) &&
        (memcmp(data, check, length) == 0))
    {
      return true;
    }
  }
  return false;
}

void mainLoop(void)
{
  uint8_t data[24];
  uint32_t r;

  //reset
  i2c_write_register(0xE0, 0xB6);
  // After a soft reset the BME280 copies its calibration (NVM) into the
  // trimming registers (start-up time: 2 ms, status bit 0 "im_update" = 1
  // during the copy). Reading the trimming parameters during this copy gives
  // wrong values, kept until the process is restarted (e.g. 171.8 degC).
  bme280_waitNvmCopy();

  r = i2c_read_register(0xD0, data, 1);
  if ((r != 1) || (data[0] != BME280_ID))
  {
    syslog(LOG_EMERG, "ERROR wrong device ID (0x%.2x != 0x%.2x)", BME280_ID, data[0]);
    exit(EXIT_FAILURE);
  }

  //read trimming parameter (twice, until two identical reads)
  if (!bme280_readStable(0x88, data, 24))
  {
    syslog(LOG_EMERG, "ERROR unable to read trimming register");
    exit(EXIT_FAILURE);
  }

  trimParam.dig_T1 = ((uint16_t) data[1]) << 8 | data[0];
  trimParam.dig_T2 = ((uint16_t) data[3]) << 8 | data[2];
  trimParam.dig_T3 = ((uint16_t) data[5]) << 8 | data[4];

  trimParam.dig_P1 = ((uint16_t) data[7]) << 8 | data[6];
  trimParam.dig_P2 = ((uint16_t) data[9]) << 8 | data[8];
  trimParam.dig_P3 = ((uint16_t) data[11]) << 8 | data[10];
  trimParam.dig_P4 = ((uint16_t) data[13]) << 8 | data[12];
  trimParam.dig_P5 = ((uint16_t) data[15]) << 8 | data[14];
  trimParam.dig_P6 = ((uint16_t) data[17]) << 8 | data[16];
  trimParam.dig_P7 = ((uint16_t) data[19]) << 8 | data[18];
  trimParam.dig_P8 = ((uint16_t) data[21]) << 8 | data[20];
  trimParam.dig_P9 = ((uint16_t) data[23]) << 8 | data[22];

  if (!bme280_readStable(0xA1, data, 1))
  {
    syslog(LOG_EMERG, "ERROR unable to read trimming register");
    exit(EXIT_FAILURE);
  }

  trimParam.dig_H1 = data[0];

  if (!bme280_readStable(0xE1, data, 7))
  {
    syslog(LOG_EMERG, "ERROR unable to read trimming register");
    exit(EXIT_FAILURE);
  }

  trimParam.dig_H2 = ((uint16_t) data[1]) << 8 | data[0]; //E2 .. E1
  trimParam.dig_H3 = data[2]; // E3
  trimParam.dig_H4 = (data[3] << 4) | (data[4] & 0x0F); // E4 .. E5
  trimParam.dig_H5 = (data[5] << 4) | ((data[4] & 0xF0) >> 4); // E5 .. E6
  trimParam.dig_H6 = data[6];

  // dig_T1 and dig_P1 are never 0 (nor 0xFFFF) on a programmed device
  if ((trimParam.dig_T1 == 0) || (trimParam.dig_T1 == 0xFFFF) || (trimParam.dig_P1 == 0) || (trimParam.dig_P1 == 0xFFFF))
  {
    syslog(LOG_EMERG, "ERROR invalid trimming parameters (T1 = 0x%.4x, P1 = 0x%.4x)", trimParam.dig_T1, trimParam.dig_P1);
    exit(EXIT_FAILURE);
  }
  syslog(LOG_INFO, "trimming parameters: T1 = %u, T2 = %d, T3 = %d, P1 = %u", trimParam.dig_T1, trimParam.dig_T2,
         trimParam.dig_T3, trimParam.dig_P1);

  if (DEBUG_ON)
  {
    fprintf(stdout, "trimParam.dig_T1 = %d (0x%.4x)\n", trimParam.dig_T1, trimParam.dig_T1);
    fprintf(stdout, "trimParam.dig_T2 = %d (0x%.4x)\n", trimParam.dig_T2, trimParam.dig_T2);
    fprintf(stdout, "trimParam.dig_T3 = %d (0x%.4x)\n", trimParam.dig_T3, trimParam.dig_T3);

    fprintf(stdout, "trimParam.dig_P1 = %d (0x%.4x)\n", trimParam.dig_P1, trimParam.dig_P1);
    fprintf(stdout, "trimParam.dig_P2 = %d (0x%.4x)\n", trimParam.dig_P2, trimParam.dig_P2);
    fprintf(stdout, "trimParam.dig_P3 = %d (0x%.4x)\n", trimParam.dig_P3, trimParam.dig_P3);
    fprintf(stdout, "trimParam.dig_P4 = %d (0x%.4x)\n", trimParam.dig_P4, trimParam.dig_P4);
    fprintf(stdout, "trimParam.dig_P5 = %d (0x%.4x)\n", trimParam.dig_P5, trimParam.dig_P5);
    fprintf(stdout, "trimParam.dig_P6 = %d (0x%.4x)\n", trimParam.dig_P6, trimParam.dig_P6);
    fprintf(stdout, "trimParam.dig_P7 = %d (0x%.4x)\n", trimParam.dig_P7, trimParam.dig_P7);
    fprintf(stdout, "trimParam.dig_P8 = %d (0x%.4x)\n", trimParam.dig_P8, trimParam.dig_P8);
    fprintf(stdout, "trimParam.dig_P9 = %d (0x%.4x)\n", trimParam.dig_P9, trimParam.dig_P9);

    fprintf(stdout, "trimParam.dig_H1 = %d (0x%.1x)\n", trimParam.dig_H1, trimParam.dig_H1);
    fprintf(stdout, "trimParam.dig_H2 = %d (0x%.2x)\n", trimParam.dig_H2, trimParam.dig_H2);
    fprintf(stdout, "trimParam.dig_H3 = %d (0x%.1x)\n", trimParam.dig_H3, trimParam.dig_H3);
    fprintf(stdout, "trimParam.dig_H4 = %d (0x%.2x)\n", trimParam.dig_H4, trimParam.dig_H4);
    fprintf(stdout, "trimParam.dig_H5 = %d (0x%.2x)\n", trimParam.dig_H5, trimParam.dig_H5);
    fprintf(stdout, "trimParam.dig_H6 = %d (0x%.1x)\n", trimParam.dig_H6, trimParam.dig_H6);
  }

  uint32_t pressureRaw;
  uint32_t temperatureRaw;
  uint32_t humidityRaw;
  int32_t t_fine;

  double temperature;
  double pressure;
  double humidity;

  struct timespec waitTime;
  while (1)
  {
    i2c_read_register(0xF3, data, 1);

    i2c_write_register(0xF5, 0x00);
    i2c_write_register(0xF2, 0x01);
    i2c_write_register(0xF4, 0x25);

    i2c_read_register(0xF3, data, 1);
    while ((data[0] & 0x09) != 0x00)
    {
      i2c_read_register(0xF3, data, 1);
    }

    i2c_read_register(0xF7, data, 8);
    pressureRaw = (((uint32_t) data[0]) << 12) | (((uint32_t) data[1]) << 4) | ((data[2] & 0xF0) >> 4) ;
    temperatureRaw = (((uint32_t) data[3]) << 12) | (((uint32_t) data[4]) << 4) | ((data[5] & 0xF0) >> 4) ;
    humidityRaw = (((uint32_t) data[6]) << 8) | data[7] ;

    //fprintf(stdout, "p = 0x%x, t = 0x%x, h = 0x%x\n", pressureRaw, temperatureRaw, humidityRaw);

    temperature = bme280_getTemperature(&trimParam, temperatureRaw, &t_fine);
    pressure = bme280_getPressure(&trimParam, t_fine, pressureRaw);
    humidity = bme280_getHumidity(&trimParam, t_fine, humidityRaw);

    // Out of the sensor range: the compensation is wrong. Exit in error so that
    // systemd restarts the daemon, which resets the device and reads the
    // trimming parameters again.
    if ((temperature < BME280_TEMP_MIN) || (temperature > BME280_TEMP_MAX) ||
        (pressure < BME280_PRESS_MIN) || (pressure > BME280_PRESS_MAX))
    {
      syslog(LOG_EMERG, "ERROR implausible values: temperature = %.1f, pressure = %.2f, restarting", temperature, pressure);
      exit(EXIT_FAILURE);
    }

    config_altitude = 96.;
    double a = 1 - (config_altitude / 44330.);
    double pressureAtSeaLevel = pressure / pow(a, 5.255);

    //fprintf(stdout, "temperature = %f, humidity = %f, pressure = %f (at sea level: %f)\n", temperature, humidity, pressure,
    //        pressureAtSeaLevel);
    build_commandline(pressureAtSeaLevel, temperature);
    //fprintf(stdout, "waiting for next cycle\n");
    waitTime.tv_sec = MAIN_LOOP_WAIT_TIME;
    waitTime.tv_nsec = 0;
    nanosleep(&waitTime, NULL);
  }
}


double bme280_getTemperature(trimmingParameter* trimParam, uint32_t temperatureRaw, int32_t* pTFine)
{
  int32_t var1;
  int32_t var2;
  int32_t t;
  int32_t t_fine;

  int32_t adc_T = (int32_t) temperatureRaw;
  var1 = ((((adc_T >> 3) - ((int32_t) trimParam->dig_T1 << 1))) * ((int32_t) trimParam->dig_T2)) >> 11;
  var2 = (((((adc_T >> 4) - ((int32_t) trimParam->dig_T1)) * ((adc_T >> 4) - ((int32_t) trimParam->dig_T1))) >> 12) *
          ((int32_t) trimParam->dig_T3)) >> 14;

  t_fine = var1 + var2;
  t = (t_fine * 5 + 128) >> 8;

  *pTFine = t_fine;
  return t / 100.0;
}

double bme280_getPressure(trimmingParameter* trimParam, int32_t t_fine, uint32_t pressureRaw)
{
  int64_t var1;
  int64_t var2;
  int64_t p;

  var1 = ((int64_t) t_fine) - 128000;
  var2 = var1 * var1 * (int64_t) trimParam->dig_P6;
  var2 = var2 + ((var1 * (int64_t) trimParam->dig_P5) << 17);
  var2 = var2 + (((int64_t) trimParam->dig_P4) << 35);
  var1 = ((var1 * var1 * (int64_t) trimParam->dig_P3) >> 8) + ((var1 * (int64_t) trimParam->dig_P2) << 12);
  var1 = (((((int64_t)1) << 47) + var1)) * ((int64_t) trimParam->dig_P1) >> 33;

  if (var1 == 0)
  {
    syslog(LOG_NOTICE, "var1 = 0, no pressure calculated");
    return 0; // avoid exception caused by division by zero
  }

  p = 1048576 - pressureRaw;
  p = (((p << 31) - var2) * 3125) / var1;
  var1 = (((int64_t) trimParam->dig_P9) * (p >> 13) * (p >> 13)) >> 25;
  var2 = (((int64_t) trimParam->dig_P8) * p) >> 19;
  p = ((p + var1 + var2) >> 8) + (((int64_t) trimParam->dig_P7) << 4);

  double pressure = p / 25600.;

  return pressure;
}


double bme280_getHumidity(trimmingParameter* trimParam, int32_t t_fine, uint32_t humidityRaw)
{
  int32_t v_x1_u32r;
  v_x1_u32r = (t_fine - ((int32_t)76800));
  v_x1_u32r = (((((humidityRaw << 14) - (((int32_t) trimParam->dig_H4) << 20) - (((int32_t) trimParam->dig_H5) *
                  v_x1_u32r)) +
                 ((int32_t)16384)) >> 15) *
               (((((((v_x1_u32r * ((int32_t) trimParam->dig_H6)) >> 10) *
                    (((v_x1_u32r * ((int32_t) trimParam->dig_H3)) >> 11) + ((int32_t)32768))) >> 10) + ((int32_t)2097152)) * ((
                          int32_t) trimParam->dig_H2) + 8192) >> 14));

  v_x1_u32r = (v_x1_u32r - (((((v_x1_u32r >> 15) * (v_x1_u32r >> 15)) >> 7) * ((int32_t) trimParam->dig_H1)) >> 4));
  v_x1_u32r = (v_x1_u32r < 0 ? 0 : v_x1_u32r);
  v_x1_u32r = (v_x1_u32r > 419430400 ? 419430400 : v_x1_u32r);

  uint32_t h = (uint32_t)(v_x1_u32r >> 12);
  double humidity = h / 1024.;
  return humidity;
}

static void build_commandline(double pressureAtSeaLevel, double temperature)
{
  char commandline[CMD_LINE_SIZE];

  //average ==> 1013.25hPa
  //   fprintf(stdout, "temperature = %d\n", temperature);
  //   fprintf(stdout, "notice: average pressure 1013.25hPa\n");
  //   fprintf(stdout, "pressure seen at sea level = %f hPa\n", pressureAtSeaLevel / 100);

  snprintf(commandline, CMD_LINE_SIZE, "%s address=%s id=1 temp=%.1f id=2 press=%.2f",
           config_scriptName,
           I2C_ADDRESS,
           temperature,
           pressureAtSeaLevel
          );
  syslog(LOG_DEBUG, "commandline: %s", commandline);
  //   fprintf(stdout, "%s\n", commandline);
  system(commandline);
}

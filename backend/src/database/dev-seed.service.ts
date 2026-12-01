import { Injectable, Logger, OnModuleInit } from '@nestjs/common'
import { InjectRepository } from '@nestjs/typeorm'
import { Repository } from 'typeorm'
import { existsSync, readdirSync, statSync } from 'node:fs'
import { basename, join } from 'node:path'
import { Device } from './entities/device.entity.js'
import { Event } from './entities/event.entity.js'

@Injectable()
export class DevSeedService implements OnModuleInit {
  private readonly logger = new Logger(DevSeedService.name)

  constructor (
    @InjectRepository(Device) private readonly deviceRepo: Repository<Device>,
    @InjectRepository(Event) private readonly eventRepo: Repository<Event>
  ) {}

  async onModuleInit () {
    if (process.env.NODE_ENV === 'production') {
      return
    }

    const deviceId = 'robotica-camera-01'
    await this.deviceRepo.save({
      id: deviceId,
      name: 'Cámara Entrada Lab',
      streamUrl: 'http://192.168.1.50:81/stream',
      status: 'online',
      lastSeenAt: new Date()
    })

    const count = await this.eventRepo.count()
    if (count > 0) return

    const storageBase = process.env.STORAGE_PATH || '/app/storage'
    if (!existsSync(storageBase)) return

    const mp4Files = this.findMp4Files(storageBase)
    for (const filePath of mp4Files) {
      const stat = statSync(filePath)
      const eventId = basename(filePath, '.mp4')
      const startedAt = stat.mtime
      const durationSeconds = 300

      await this.eventRepo.save(
        this.eventRepo.create({
          eventId,
          deviceId,
          startedAt,
          endedAt: new Date(startedAt.getTime() + durationSeconds * 1000),
          durationSeconds,
          videoPath: filePath,
          sizeBytes: stat.size,
          status: 'completed'
        })
      )
    }

    this.logger.log(`Desarrollo: ${mp4Files.length} videos de ${storageBase} registrados en PostgreSQL`)
  }

  private findMp4Files (dir: string): string[] {
    const results: string[] = []
    for (const entry of readdirSync(dir, { withFileTypes: true })) {
      const fullPath = join(dir, entry.name)
      if (entry.isDirectory()) {
        results.push(...this.findMp4Files(fullPath))
      } else if (entry.isFile() && entry.name.endsWith('.mp4')) {
        results.push(fullPath)
      }
    }
    return results
  }
}

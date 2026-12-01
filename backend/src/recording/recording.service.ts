import { Injectable, Logger } from '@nestjs/common'
import { InjectRepository } from '@nestjs/typeorm'
import { Repository } from 'typeorm'
import { Event } from '../database/entities/event.entity.js'
import { Config } from '../database/entities/config.entity.js'
import { FfmpegChildProcess, FfmpegCloseResult, buildRecordingOutputPath, readFileSizeSafe, spawnFfmpegRecording } from './recording.helpers.js'

interface ActiveRecording {
  eventId: string
  dbId: string
  outputPath: string
  startedAt: Date
  process: FfmpegChildProcess
  inactivityTimer: ReturnType<typeof setTimeout>
  inactivitySeconds: number
  closePromise: Promise<FfmpegCloseResult>
  closed: boolean
  stopping: boolean
  finalized: boolean
  spawnError: string | null
}

@Injectable()
export class RecordingService {
  private readonly logger = new Logger(RecordingService.name)
  private readonly active = new Map<string, ActiveRecording>()

  constructor(
    @InjectRepository(Event) private readonly eventRepo: Repository<Event>,
    @InjectRepository(Config) private readonly configRepo: Repository<Config>
  ) { }

  async handleMotionDetected(deviceId: string, eventId: string, streamUrl: string) {
    const existing = this.active.get(deviceId)

    if (existing) {
      this.handleExistingRecording(deviceId, existing, eventId)
      return
    }

    const duplicatedEvent = await this.eventRepo.findOne({ where: { eventId } })
    if (duplicatedEvent) {
      this.logger.warn(`El evento ${eventId} ya existe en PostgreSQL`)
      return
    }

    const config = await this.configRepo.findOne({ where: { id: 1 } })
    const inactivitySeconds = config?.durationSeconds ?? 90
    const outputPath = buildRecordingOutputPath(eventId)
    const eventEntity = await this.eventRepo.save(this.eventRepo.create({ eventId, deviceId, videoPath: outputPath, status: 'recording' }))
    const recording = this.createActiveRecording(deviceId, eventId, streamUrl, outputPath, eventEntity, inactivitySeconds)

    this.active.set(deviceId, recording)
    this.resetInactivityTimer(deviceId, recording)
    this.logger.log(`Grabación iniciada: ${eventId} (inactividad: ${inactivitySeconds}s)`)
  }

  handlePresenceCleared(deviceId: string) {
    const recording = this.active.get(deviceId)

    if (!recording || recording.stopping || recording.closed) {
      return
    }

    this.resetInactivityTimer(deviceId, recording)
    this.logger.log(`Presencia finalizada para ${deviceId}; esperando ${recording.inactivitySeconds}s de inactividad`)
  }

  async stopRecording(deviceId: string) {
    const recording = this.active.get(deviceId)

    if (!recording || recording.stopping) {
      return
    }

    recording.stopping = true
    clearTimeout(recording.inactivityTimer)

    const forceKillTimer = this.requestGracefulStop(recording)
    const result = await recording.closePromise

    if (forceKillTimer) {
      clearTimeout(forceKillTimer)
    }

    await this.finalizeRecording(deviceId, recording, result.code, result.signal)
  }

  private handleExistingRecording(deviceId: string, existing: ActiveRecording, eventId: string) {
    if (existing.eventId === eventId) {
      this.logger.warn(`Evento duplicado ignorado: ${eventId}`)
      return
    }

    if (existing.stopping || existing.closed) {
      this.logger.warn(`Se recibió movimiento mientras finalizaba la grabación de ${deviceId}`)
      return
    }

    this.resetInactivityTimer(deviceId, existing)
    this.logger.log(`Grabación extendida por nuevo movimiento: ${existing.eventId}`)
  }

  private createActiveRecording(deviceId: string, eventId: string, streamUrl: string, outputPath: string, eventEntity: Event, inactivitySeconds: number): ActiveRecording {
    const ffmpeg = spawnFfmpegRecording(streamUrl, outputPath)

    let resolveClose!: (result: FfmpegCloseResult) => void
    const closePromise = new Promise<FfmpegCloseResult>((resolve) => { resolveClose = resolve })
    const recording: ActiveRecording = { eventId, dbId: eventEntity.id, outputPath, startedAt: eventEntity.startedAt, process: ffmpeg, inactivityTimer: undefined as unknown as ReturnType<typeof setTimeout>, inactivitySeconds, closePromise, closed: false, stopping: false, finalized: false, spawnError: null }

    this.attachFfmpegListeners(deviceId, recording, resolveClose)
    return recording
  }

  private attachFfmpegListeners(deviceId: string, recording: ActiveRecording, resolveClose: (result: FfmpegCloseResult) => void) {
    const { eventId, process: ffmpeg } = recording

    ffmpeg.on('error', (err) => {
      recording.spawnError = err.message
      this.logger.error(`Error al iniciar FFmpeg para ${eventId}: ${err.message}`)
    })

    ffmpeg.stderr.on('data', (data: Buffer) => {
      const message = data.toString().trim()
      if (message) {
        this.logger.warn(`FFmpeg [${eventId}]: ${message}`)
      }
    })

    ffmpeg.once('close', (code, signal) => {
      recording.closed = true
      clearTimeout(recording.inactivityTimer)
      resolveClose({ code, signal })

      this.logger.log(`FFmpeg finalizado para ${eventId}. Código: ${code}, señal: ${signal}`)

      if (!recording.stopping) {
        void this.finalizeRecording(deviceId, recording, code, signal)
      }
    })
  }

  private requestGracefulStop(recording: ActiveRecording): ReturnType<typeof setTimeout> | undefined {
    if (recording.closed) {
      return undefined
    }

    try {
      recording.process.stdin.end('q\n')
    } catch (error) {
      this.logger.warn(`No se pudo enviar el comando de cierre a FFmpeg: ${error}`)
    }

    return setTimeout(() => {
      if (!recording.closed) {
        this.logger.warn(`FFmpeg no respondió al cierre normal. Forzando finalización de ${recording.eventId}`)
        recording.process.kill('SIGTERM')
      }
    }, 20_000)
  }

  private resetInactivityTimer(deviceId: string, recording: ActiveRecording) {
    clearTimeout(recording.inactivityTimer)
    recording.inactivityTimer = setTimeout(() => {
      this.logger.log(`Tiempo de inactividad cumplido para ${recording.eventId}`)
      void this.stopRecording(deviceId)
    }, recording.inactivitySeconds * 1000)
  }

  private async finalizeRecording(deviceId: string, recording: ActiveRecording, exitCode: number | null, signal: NodeJS.Signals | null = null) {
    if (recording.finalized) {
      return
    }

    recording.finalized = true
    clearTimeout(recording.inactivityTimer)

    if (this.active.get(deviceId) === recording) {
      this.active.delete(deviceId)
    }

    const endedAt = new Date()
    const durationSeconds = Math.max(0, Math.round((endedAt.getTime() - recording.startedAt.getTime()) / 1000))
    const sizeBytes = readFileSizeSafe(recording.outputPath)
    const successful = exitCode === 0 && recording.spawnError === null && sizeBytes > 0

    try {
      await this.eventRepo.update(recording.dbId, { endedAt, durationSeconds, sizeBytes, status: successful ? 'completed' : 'failed' })

      if (successful) {
        this.logger.log(
          `Grabación completada: ${recording.eventId} (${durationSeconds}s, ${sizeBytes} bytes)`
        )
      } else {
        this.logger.error(`Grabación fallida: ${recording.eventId}. Código: ${exitCode}, señal: ${signal}, ` + `error: ${recording.spawnError}, tamaño: ${sizeBytes} bytes`)
      }
    } catch (error) {
      this.logger.error(
        `No se pudo actualizar el evento ${recording.eventId} en PostgreSQL: ${error}`
      )
    }
  }
}